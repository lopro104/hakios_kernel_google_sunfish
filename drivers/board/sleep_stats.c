/*
 * What keeps the SoC awake, to be looked at (SM7150; nothing here writes to the chip, nothing runs by itself):
 *
 *   sysctl kern.hakios.sleep_stats    the chip's own sleep records: how often it and its processors slept, and how long
 *   sysctl kern.hakios.clocks_on      the clocks and power domains that are on now, by name
 *
 * The records (after 60ae2319 and 91456a1d of the davinci port, which logs them while the screen is dark):
 *  - aosd, cxsd, ddr: the always-on processor's, in its message RAM at 0x0c300000, where the word at 0x0c3f0004 says; 32
 *    bytes each: four letters, a count, last entered, last left, time in all (19.2 MHz ticks). aosd: the crystal off;
 *    cxsd: the chip's main rail down. Vendor drivers/soc/qcom/rpm_stats.c.
 *  - mpss, adsp, cdsp, slpi: the other processors', SMEM items 605 to 608 (rpmh_master_stat.c), a version instead of the
 *    letters. Entered later than left: asleep now.
 */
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

#define AOP_RAM         0x0c300000u
#define AOP_RAM_SIZE    0x00100000u
#define AOP_OFFSET_WORD 0x0c3f0004u
#define RECORD_SIZE     32u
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

static int
sysctl_sleep_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2, oidp)
	static const struct { const char *name; uint16_t host; uint16_t item; } masters[] = {
		{ "mpss", 1, 605 }, { "adsp", 2, 606 }, { "cdsp", 5, 607 }, { "slpi", 3, 608 }, { "gpu", 0, 609 }, { "display", 0, 610 },
	};
	static vm_offset_t aop_word;
	static struct hakios_smem smem;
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
	if (smem.at == NULL && board->ipc.smem != 0 && board->ipc.smem_size != 0) {
		smem.at = (const volatile uint8_t *)ml_io_map_wcomb(board->ipc.smem, board->ipc.smem_size);
		smem.size = smem.at != NULL ? board->ipc.smem_size : 0;
	}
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

SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, sleep_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_sleep_stats, "A",
    "the SoC's own records of its sleep and its processors'");
SYSCTL_PROC(_kern_hakios, OID_AUTO, clocks_on, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_clocks_on, "A",
    "the clocks and power domains of the SoC that are on now");
