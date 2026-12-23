/*
 * What keeps the SoC awake, to be looked at (SM7150; nothing here writes to the chip, nothing runs by itself):
 *
 *   sysctl kern.hakios.sleep_stats    the chip's own sleep records: how often it and its processors slept, and how long
 *   sysctl kern.hakios.clocks_on      the clocks and power domains that are on now, by name
 *   sysctl kern.hakios.sleep_votes    what the chip would be told as the processors go down and come back (the RSC's sleep
 *                                     and wake commands), and which interrupts would wake it (the PDC)
 *
 * The records (after 60ae2319 and 91456a1d of the davinci port, which logs them while the screen is dark):
 *  - aosd, cxsd, ddr: the always-on processor's, in its message RAM at 0x0c300000, where the word at 0x0c3f0004 says; 32
 *    bytes each: four letters, a count, last entered, last left, time in all (19.2 MHz ticks). aosd: the crystal off;
 *    cxsd: the chip's main rail down. Vendor drivers/soc/qcom/rpm_stats.c.
 *  - mpss, adsp, cdsp, slpi: the other processors', SMEM items 605 to 608 (rpmh_master_stat.c), a version instead of the
 *    letters. Entered later than left: asleep now.
 */
#include <kern/clock.h>            /* delay() */
#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "mmio.h"
#include "smem.h"
#include "sm7150_clocks.h"
#include "ufshc.h"

#define AOP_RAM         0x0c300000u
#define AOP_RAM_SIZE    0x00100000u
#define AOP_OFFSET_WORD 0x0c3f0004u
#define RECORD_SIZE     32u
extern int64_t psci_smp_stat(uint32_t power_state, unsigned what);      /* osfmk/arm64/psci_smp.c */
#define TICKS_PER_MS    19200u

static bool
is_sm7150(void)
{
	const struct hakios_board *board = hakios_board();

	return board != NULL && board->soc != NULL && strcmp(board->soc, "sm7150") == 0;
}

static size_t
record_print(char *out, size_t size, const char *name, const uint32_t w[8])
{
	const uint64_t entered = (uint64_t)w[3] << 32 | w[2], left = (uint64_t)w[5] << 32 | w[4];
	const uint64_t now = __builtin_arm_rsr64("CNTVCT_EL0");
	uint64_t slept = (uint64_t)w[7] << 32 | w[6];
	const bool asleep = entered > left && entered <= now;

	slept += asleep ? now - entered : 0;
	return (size_t)scnprintf(out, size, "%s: %u times, %llu ms%s\n", name, w[1], slept / TICKS_PER_MS, asleep ? ", asleep now" : "");
}

static struct hakios_smem smem;

static bool
smem_ready(const struct hakios_board *board)
{
	if (smem.at == NULL && board->ipc.smem != 0 && board->ipc.smem_size != 0) {
		smem.at = (const volatile uint8_t *)ml_io_map_wcomb(board->ipc.smem, board->ipc.smem_size);
		smem.size = smem.at != NULL ? board->ipc.smem_size : 0;
	}
	return smem.at != NULL;
}

static int
sysctl_sleep_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2, oidp)
	static const struct { const char *name; uint16_t host; uint16_t item; } masters[] = {
		{ "mpss", 1, 605 }, { "adsp", 2, 606 }, { "cdsp", 5, 607 }, { "slpi", 3, 608 }, { "gpu", 0, 609 }, { "display", 0, 610 },
	};
	static vm_offset_t aop_word;
	const struct hakios_board *board = hakios_board();
	char text[900];
	size_t at;
	uint32_t offset, w[8];

	if (!is_sm7150()) {
		return ENOTSUP;
	}
	if (aop_word == 0) {
		aop_word = ml_io_map(AOP_OFFSET_WORD & ~0xfffu, 0x1000);
	}
	at = (size_t)scnprintf(text, sizeof(text), "since the start: %llu ms\n", __builtin_arm_rsr64("CNTVCT_EL0") / TICKS_PER_MS);
	offset = rd(aop_word + (AOP_OFFSET_WORD & 0xfffu));
	if (offset >= 0xf0000u && offset <= 0xf1000u - 3 * RECORD_SIZE && (offset & 3) == 0) {
		/* (the page of the word itself, where the davinci's are; another place is said, not followed) */
		for (uint32_t i = 0; i < 3; i++) {
			char name[5] = "";

			for (uint32_t k = 0; k < 8; k++) {
				w[k] = rd(aop_word + (offset & 0xfffu) + i * RECORD_SIZE + k * 4);
			}
			for (uint32_t c = 0; c < 4; c++) {
				const char letter = (char)(w[0] >> (8 * c));

				name[c] = letter >= '!' && letter <= '~' ? letter : (letter == 0 ? 0 : '?');
			}
			at += record_print(text + at, sizeof(text) - at, name, w);
		}
	} else {
		at += (size_t)scnprintf(text + at, sizeof(text) - at, "aop: records at offset %#x: not looked at\n", offset);
	}
	(void)smem_ready(board);
	for (unsigned i = 0; i < sizeof(masters) / sizeof(masters[0]); i++) {
		uint32_t size = 0, item = smem.at == NULL ? 0 : hakios_smem_item(&smem, 0, masters[i].host, masters[i].item, &size);

		if (item == 0 || size < sizeof(w) || !hakios_smem_peek(&smem, item, w, sizeof(w))) {
			at += (size_t)scnprintf(text + at, sizeof(text) - at, "%s: no record\n", masters[i].name);
			continue;
		}
		at += record_print(text + at, sizeof(text) - at, masters[i].name, w);
	}
	return SYSCTL_OUT(req, text, at + 1);
}

/*
 * A multimedia block's registers answer only while its bus clock runs (a read without it stalls the bus for good): that
 * is one of GCC's clocks, looked at first.
 */
static const struct { const char *name; uint32_t base, size, gate; } blocks[CC_BLOCKS] = {
	[CC_GCC] = { "gcc", 0x00100000u, 0x90000u, 0 }, [CC_DISPCC] = { "disp", 0x0af00000u, 0x10000u, 0xb00cu },
	[CC_VIDEOCC] = { "video", 0x0ab00000u, 0x1000u, 0xb004u }, [CC_CAMCC] = { "cam", 0x0ad00000u, 0xe000u, 0xb008u },
	[CC_GPUCC] = { "gpu", 0x05090000u, 0x9000u, 0x71004u },
};

static int
sysctl_clocks_on SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2, oidp)
	static vm_offset_t mapped[CC_BLOCKS];
	const size_t size = 8192;
	size_t at = 0;
	char *text;
	int error;

	if (!is_sm7150()) {
		return ENOTSUP;
	}
	if ((text = kalloc_data(size, Z_WAITOK | Z_ZERO)) == NULL) {
		return ENOMEM;
	}
	for (unsigned b = 0; b < CC_BLOCKS; b++) {
		unsigned looked = 0, on = 0;

		if (mapped[b] == 0) {
			mapped[b] = ml_io_map(blocks[b].base, blocks[b].size);
		}
		if (blocks[b].gate != 0 && (rd(mapped[CC_GCC] + blocks[b].gate) & 0x80000000u)) {
			at += (size_t)scnprintf(text + at, size - at, "%s: its bus clock is off: not looked at\n", blocks[b].name);
			continue;
		}
		at += (size_t)scnprintf(text + at, size - at, "%s:", blocks[b].name);
		for (unsigned i = 0; i < sizeof(sm7150_clocks) / sizeof(sm7150_clocks[0]); i++) {
			bool set;

			if (sm7150_clocks[i].block != b || sm7150_clocks[i].at > blocks[b].size - 4) {
				continue;
			}
			looked++;
			set = (rd(mapped[b] + sm7150_clocks[i].at) & 0x80000000u) != 0;
			if (set == sm7150_clocks[i].domain) {
				on++;
				at += (size_t)scnprintf(text + at, size - at, " %s%s", sm7150_clocks[i].name, sm7150_clocks[i].domain ? "[power]" : "");
			}
		}
		at += (size_t)scnprintf(text + at, size - at, " (%u of %u on)\n", on, looked);
	}
	error = SYSCTL_OUT(req, text, at + 1);
	kfree_data(text, size);
	return error;
}

/*
 * The application processors' RSC (0x18220000; vendor drivers/mailbox/qcom-rpmh-mailbox.c, sdmmagpie.dtsi): command sets
 * 0-1 active, 2-4 sent as the last processor goes down, 5-7 as the first comes back. And the PDC (0x0b220000; pdc.c,
 * pdc-sdmmagpie.c), which watches the interrupts while the GIC cannot: 126 inputs, an enable bit and a kind each.
 */
#define RSC_PAGE        0x18220000u
#define RSC_SIZE        0x4000u
#define RSC_TCS         0xd00u
#define RSC_TCS_STRIDE  0x2a0u
#define RSC_CMD_STRIDE  0x14u
#define RSC_SETS        8u
#define PDC_BASE        0x0b220000u
#define PDC_INPUTS      126u

static int
sysctl_sleep_votes SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2, oidp)
	static vm_offset_t rsc, pdc, apss;
	static const uint32_t states[] = { 0x40000003u, 0x40000004u, 0x41000044u, 0x41002244u, 0x4100c244u };
	const size_t size = 8192;
	size_t at = 0;
	uint32_t config, commands;
	char *text;
	int error;

	if (!is_sm7150()) {
		return ENOTSUP;
	}
	if (rsc == 0) {
		rsc = ml_io_map(RSC_PAGE, RSC_SIZE);
	}
	if (pdc == 0) {
		pdc = ml_io_map(PDC_BASE, 0x1000);
	}
	if ((text = kalloc_data(size, Z_WAITOK | Z_ZERO)) == NULL) {
		return ENOMEM;
	}
	config = rd(rsc + 0x0c);
	commands = MIN((config >> 27) & 0x1fu, 16u);
	at += (size_t)scnprintf(text, size, "rsc: id %#x, solver %#x, config %#x; its first words:", rd(rsc), rd(rsc + 4), config);
	for (uint32_t o = 0x10; o < 0x60; o += 4) {
		at += (size_t)scnprintf(text + at, size - at, " %x", rd(rsc + o));
	}
	for (uint32_t t = 0; t < RSC_SETS; t++) {
		const vm_offset_t set = rsc + RSC_TCS + t * RSC_TCS_STRIDE;
		const uint32_t enabled = rd(set + 0x1c);

		at += (size_t)scnprintf(text + at, size - at, "\n%s %u: enable %#x wait %#x control %#x status %#x",
		    t < 2 ? "active" : t < 5 ? "sleep" : "wake", t, enabled, rd(set + 0x10), rd(set + 0x14), rd(set + 0x18));
		for (uint32_t c = 0; c < commands; c++) {
			const vm_offset_t cmd = set + c * RSC_CMD_STRIDE;

			/* (after a sleep the sets are off again, but what became of each command stays: 0x100 sent, 0x10000 done) */
			if ((enabled & (1u << c)) || (t >= 2 && rd(cmd + 0x34) != 0)) {
				at += (size_t)scnprintf(text + at, size - at, " [%x]=%x(%x)", rd(cmd + 0x34), rd(cmd + 0x38), rd(cmd + 0x3c));
			}
		}
	}
	at += (size_t)scnprintf(text + at, size - at, "\npdc: inputs on:");
	for (uint32_t i = 0; i < PDC_INPUTS; i++) {
		if (rd(pdc + 0x10 + i / 32 * 4) & (1u << (i % 32))) {
			at += (size_t)scnprintf(text + at, size - at, " %u(%u)", i, rd(pdc + 0x110 + i * 4));
		}
	}
	/*
	 * The PDC's marks of the application processors' last way down and up (vendor rpmh_master_stat.c, 0x0b221200): only a
	 * way through the RSC sets them.
	 */
	{
		static const char *const marks[4] = { "down begun", "up ended", "down ended", "up begun" };

		if (apss == 0) {
			apss = ml_io_map(PDC_BASE + 0x1000u, 0x1000);
		}
		at += (size_t)scnprintf(text + at, size - at, "\nthe processors' way down and up, now %llu:", __builtin_arm_rsr64("CNTVCT_EL0"));
		for (uint32_t u = 0; u < 4; u++) {
			const vm_offset_t unit = apss + 0x200 + u * 0x14;

			at += (size_t)scnprintf(text + at, size - at, " %s %llu(%x)", marks[u],
			    (uint64_t)rd(unit + 8) << 32 | rd(unit + 4), rd(unit));
		}
	}
	/* the other processors' records, wherever they are: the shared items 600 to 620 (host, or 99 for the global part: size) */
	at += (size_t)scnprintf(text + at, size - at, "\nshared items 600-620:");
	for (uint16_t host = 1; smem_ready(hakios_board()) && host < 12; host++) {
		for (uint32_t item = 600; item <= 620; item++) {
			uint32_t bytes = 0, all = 0;
			const uint32_t there = hakios_smem_item(&smem, 0, host, item, &bytes);

			/* (one in the global part is found for every host: said once) */
			if (there != 0 && (there != hakios_smem_item(&smem, SMEM_GLOBAL, SMEM_GLOBAL, item, &all) || host == 1)) {
				at += (size_t)scnprintf(text + at, size - at, " %u:%u(%u)", there == hakios_smem_item(&smem, SMEM_GLOBAL, SMEM_GLOBAL, item, &all) ? 99 : host, item, bytes);
			}
		}
	}
	at += (size_t)scnprintf(text + at, size - at, "\nthe firmware's own counts (-1: it keeps none):");
	for (unsigned i = 0; i < sizeof(states) / sizeof(states[0]); i++) {
		at += (size_t)scnprintf(text + at, size - at, " %#x %lld times %lld us", states[i], psci_smp_stat(states[i], 0),
		    psci_smp_stat(states[i], 1));
	}
	error = SYSCTL_OUT(req, text, at + 1);
	kfree_data(text, size);
	return error;
}

/*
 * kern.hakios.display_rsc: the display's own RSC (0x0af20000; vendor sde_rsc_hw.c, sde_rsc_priv.h, sdmmagpie-sde.dtsi),
 * which can hold votes of its own at RPMh: what the bootloader left in it. Its registers answer only with the display's
 * bus clock, its power switch and its two bus clocks on, so with the screen on; the last two are switched on for the read.
 */
#define DISP_RSC_BASE   0x0af20000u
#define DISP_RSC_SIZE   0x3000u
#define DISP_RSC_TCS    0x1c00u
#define DISP_RSC_SETS   4u      /* two active, one sleep, one wake */

static int
sysctl_display_rsc SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2, oidp)
	static vm_offset_t gcc, disp, rsc;
	static const uint16_t gates[2] = { 0x4004, 0x400c };
	static const struct { const char *name; uint16_t at; } words[] = {
		{ "id", 0x0 }, { "solver", 0x4 }, { "config", 0xc }, { "status0", 0x10 }, { "pdc_match_lo", 0x24 }, { "pdc_match_hi", 0x28 },
		{ "pdc_slave", 0x2c }, { "seq_busy", 0x404 }, { "seq_at", 0x408 }, { "seq_mem0", 0x600 }, { "override_ctrl", 0xc14 },
		{ "override_mode", 0xc18 }, { "modes_on", 0xc20 }, { "solver_status0", 0xc24 }, { "solver_status1", 0xc28 },
		{ "solver_status2", 0xc2c },
	};
	uint32_t was[2];
	char text[2048];
	size_t at = 0;

	if (!is_sm7150()) {
		return ENOTSUP;
	}
	if (gcc == 0) {
		gcc = ml_io_map(blocks[CC_GCC].base, blocks[CC_GCC].size);
		disp = ml_io_map(blocks[CC_DISPCC].base, blocks[CC_DISPCC].size);
		rsc = ml_io_map(DISP_RSC_BASE, DISP_RSC_SIZE);
	}
	if ((rd(gcc + blocks[CC_DISPCC].gate) & 0x80000000u) || !(rd(disp + 0x3000) & 0x80000000u)) {
		return ENXIO;           /* the screen is off (never EAGAIN: sysctl_root()'s callers then ask again for ever) */
	}
	for (unsigned i = 0; i < 2; i++) {
		was[i] = rd(disp + gates[i]);
		*(volatile uint32_t *)(disp + gates[i]) = was[i] | 1u;
		for (int n = 0; n < 1000 && (rd(disp + gates[i]) & 0x80000000u); n++) {
			delay(1);
		}
	}
	if ((rd(disp + gates[0]) & 0x80000000u) || (rd(disp + gates[1]) & 0x80000000u)) {
		at = (size_t)scnprintf(text, sizeof(text), "its bus clocks do not come on: not looked at");
	} else {
		for (unsigned i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
			at += (size_t)scnprintf(text + at, sizeof(text) - at, "%s%s %#x", i ? ", " : "", words[i].name, rd(rsc + words[i].at));
		}
		for (uint32_t t = 0; t < DISP_RSC_SETS; t++) {
			const vm_offset_t set = rsc + DISP_RSC_TCS + t * RSC_TCS_STRIDE;
			const uint32_t enabled = rd(set + 0x1c);

			at += (size_t)scnprintf(text + at, sizeof(text) - at, "\nset %u: enable %#x wait %#x control %#x status %#x", t, enabled,
			    rd(set + 0x10), rd(set + 0x14), rd(set + 0x18));
			for (uint32_t c = 0; c < 16; c++) {
				const vm_offset_t cmd = set + c * RSC_CMD_STRIDE;

				if ((enabled & (1u << c)) && at < sizeof(text) - 64) {
					at += (size_t)scnprintf(text + at, sizeof(text) - at, " [%x]=%x(%x)", rd(cmd + 0x34), rd(cmd + 0x38), rd(cmd + 0x3c));
				}
			}
		}
	}
	for (unsigned i = 0; i < 2; i++) {
		if (!(was[i] & 1u)) {
			*(volatile uint32_t *)(disp + gates[i]) = was[i] & ~1u;
		}
	}
	return SYSCTL_OUT(req, text, at + 1);
}

SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, display_rsc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_display_rsc, "A",
    "the display's own RPMh channel (with the screen on)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, sleep_votes, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_sleep_votes, "A",
    "the RSC's commands for sleep and waking, and the PDC's inputs that are on");
SYSCTL_PROC(_kern_hakios, OID_AUTO, sleep_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_sleep_stats, "A",
    "the SoC's own records of its sleep and its processors'");
SYSCTL_PROC(_kern_hakios, OID_AUTO, clocks_on, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_clocks_on, "A",
    "the clocks and power domains of the SoC that are on now");

/*
 * The storage controller's clocks for its link's rest (ufshc.c), but for the one its registers need (ufs_phy_ahb): off in this order,
 * the lanes' first, on in the other. Each as it was: bit 0 on, bit 1 the hardware may gate it; bit 31 says it stands still.
 */
extern void (*hakios_ufs_clocks)(bool on);
void sm7150_ufs_clocks_setup(void);
static vm_offset_t ufs_gcc;
#define UFS_CONTROLLER  0x01d84000u             /* sm7150.dtsi ufshc@1d84000 */

static void
ufs_clocks(bool on)
{
	static const uint32_t branches[] = { 0x7701c, 0x77018, 0x7708c, 0x77090, 0x77094, 0x77038, 0x82024 };  /* rx, tx symbol, unipro, ice, phy_aux, axi, aggre axi */
	static uint32_t was[sizeof(branches) / sizeof(branches[0])];
	const unsigned count = sizeof(branches) / sizeof(branches[0]);

	for (unsigned k = 0; k < count; k++) {
		const unsigned i = on ? count - 1 - k : k;
		volatile uint32_t *branch = (volatile uint32_t *)(ufs_gcc + branches[i]);

		if (!on) {
			was[i] = *branch;
			*branch = was[i] & ~3u;
		} else {
			*branch = was[i] & 0x7fffffffu;
			for (unsigned looks = 0; i >= 2 && (was[i] & 1u) && (*branch & 0x80000000u) && looks < 1000; looks++) {
				delay(1);
			}
		}
	}
	__builtin_arm_dsb(15);
	delay(10);
}

void
sm7150_ufs_clocks_setup(void)
{
	if (ufs_gcc == 0) {
		ufs_gcc = ml_io_map(blocks[CC_GCC].base, blocks[CC_GCC].size);
		hakios_ufs_clocks = ufs_clocks;
		ufshc_rest_setup(UFS_CONTROLLER);
	}
}
