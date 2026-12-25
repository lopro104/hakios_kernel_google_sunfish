/*
 * The audio DSP (ADSP, a Hexagon inside LPASS) of the SM7150 in the Pixel 4a: started through TrustZone and linked.
 * Milestone 0 of sound and of the sensors (which this phone has behind the same DSP): the DSP runs, says so over SMP2P,
 * and opens its GLINK channels, whose names are written down. Nothing of audio is played yet.
 *
 * Status: steps 1 to 4 RUN ON THE PHONE 2026-11-16 (logs/140814-run.log): started, SMP2P up, six channels opened by the DSP.
 *
 * The way is the modem's on this phone (hakios.mpss_sm7150.c, which runs: PAS load, SMEM, SMP2P, GLINK by polling), with
 * the DSP's own numbers, each from the phone's Android device tree (scratch/android-ref/dt, read off the phone):
 *   qcom,lpass@62400000   qcom,pas-id 1, firmware "adsp" (adsp.mdt, adsp.b02..b30 from the vendor image's /firmware),
 *                         memory-region pil_adsp 0x96b00000 size 0x2200000 (the image is linked at 0x93c00000 and
 *                         relocated: the same span), proxy supplies vdd_lpi_cx / vdd_lpi_mx (RPMh lcx.lvl, lmx.lvl,
 *                         384 = turbo), qcom,signal-aop (the always-on processor is told "adsp" is loaded)
 *   qcom,smp2p-adsp       qcom,smem <443 429>: its item 443, ours 429; remote-pid 2; qcom,ipc bit 26 (0x1a)
 *   qcom,glink/adsp       transport smem, remote-pid 2, mboxes bit 24 (0x18); the modem's are 12 and 14, as that file kicks
 * The other port of this phone (Yofuness/ios-sunfish, MIT; docs/features/audio.md) reports the same facts and that the
 * chain works there from a userland loader; nothing of its code is here.
 *
 * Boot-arg adsp=N does steps 1 to N, then stops the DSP again (unless adsp_keep=1) -- a step says what it is about to
 * do before it does it:
 *   1  reads   the shared memory's partition with the DSP (hosts 0 and 2), what items are in it; the firmware files:
 *              are they there, do they fit the reserved memory
 *   2  writes  our SMP2P item (429) and GLINK's descriptor and our FIFO (478, 479) into that partition -- BEFORE the
 *              DSP runs, so that the two never allocate in it at the same time (this side takes no SMEM lock)
 *   3  asks    RPMh for the rails, TrustZone to take the header, the place, the segments (copied here), and to
 *              authenticate and start the DSP; tells the always-on processor
 *   4  watches SMP2P (its item 443 and what it says) and GLINK (versions both ways, every channel it opens answered
 *              and named) for adsp_watch seconds (default 30)
 *   5  talks   APR on the channel apr_audio_svc, opened from here as well: is the core service's state "up", and what
 *              the audio framework says of its versions
 *   6  runs    the secondary I2S port for adsp_hold seconds (default 3): LPASS's core voted, the bit clock, the port's
 *              format, the port started, LPASS's pins 8 to 11 given to it, the clock pins looked at; then all of it back.
 *              The amplifiers stay in reset. (steps 1 to 6 seen on the phone 2026-11-16)
 *   7  ... and with the port running, the bottom speaker's amplifier (0x41) configured at -102 dB and powered up with
 *              no samples played: its PLL lock and power-up are reported, then it goes back into reset. Silent.
 *              (seen on the phone 2026-11-16: PLL_LOCK and PUP_DONE after 3 ms)
 *   8  A TONE  (instead of 7): a buffer shown to the DSP through the SMMU (stream 0x1b21), a device path (ADM) to the
 *              port, a stream (ASM) routed to it, 1 kHz at -20 dBFS written for adsp_tone seconds (default 2, at most 3);
 *              the amplifier at 0x41, adsp_below decibels down (default 30, 20 at least), on once the DSP takes the
 *              samples and never for more than 3 s; then everything back. AUDIBLE. (HEARD by the user 2026-11-16)
 *   9  SOUND   Darwin's own (/dev/hakios-audio) in place of the tone, until the run ends: the stream kept running, each
 *              period filled from what the audio server writes; the amplifier (adsp_below, default 6 dB down, 0 the
 *              loudest; the analog gain stays at its lowest) on while there is sound, paused after 3 s of silence, powered down for good on an
 *              error bit; a constant level in the samples is replaced by silence. (not yet run)
 * adsp_delay=S: seconds after the kernel's start before step 1 (default 45: the root with the firmware is mounted and
 * the modem, which shares the rails' and the always-on processor's mailboxes, has long started).
 * The important lines also go into the loader's log (the kernel's log loses its middle on a long run).
 */
#include <sys/param.h>
#include <stdarg.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/filio.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/kauth.h>
#include <kern/startup.h>
#include <kern/thread_call.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */
#include <sys/board/audio.h>
#include <sys/conf.h>
#include <sys/sysctl.h>
#include <miscfs/devfs/devfs.h>
#include <sys/ioccom.h>
#include <kern/locks.h>
#include "board.h"            /* hakios_board_has(): the Pixel 4a only */
#include "one_reader.h"

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern int hakios_rpmh_crypto_vote(uint32_t vote);
extern int hakios_rpmh_arc_votes(const char *const *res, const uint32_t *level, unsigned n);
extern int hakios_rpmh_ddr_vote(uint32_t vote, bool send);
extern uint64_t kvtophys(vm_offset_t va);
extern void loader_log_putc(char c);
extern kern_return_t thread_terminate(thread_t);
extern bool hakios_sm7150_aop_send(const char *msg);
extern bool hakios_sm7150_smmu_pages(uint32_t sid, uint64_t iova, uint64_t pa, uint32_t pages);     /* hakios.mpss_sm7150.c */
extern bool hakios_amp_prepare(uint8_t address, int vol_db);      /* hakios.cs35l41_sunfish.c */
extern bool hakios_amp_start(void);
extern void hakios_amp_stop(void);
extern bool hakios_amp_pause(void);
extern bool hakios_amp_healthy(void);
extern unsigned hakios_amp_count(void);
extern bool hakios_amp_volume(uint8_t address, int vol_db, int *before);
extern bool hakios_rt5514_gain(uint32_t steps);          /* rt5514.c: the microphone's level; 0: as for a recording */
extern uint32_t gSleepDisabledFlag;              /* iokit: nonzero, the system does not go to sleep */
extern void hakios_amp_quiesce(void);            /* hakios.mpss_sm7150.c: the one mailbox, the one sender */

#define WIMG_WCOMB              0x6u    /* VM_WIMG_WCOMB: not cacheable | coherent (osfmk/arm/memory_types.h) */
#define WIMG_IO                 0x7u    /* VM_WIMG_IO: guarded, coherent, not cacheable */
#define ADSP_MEMORY             0x96b00000ull
#define ADSP_MEMORY_SIZE        0x2200000u
#define PAS_ADSP                1
#define CHUNK                   0x100000

#define SMP2P_IN                443
#define SMP2P_OUT               429
#define KICK_GLINK              24
#define KICK_SMP2P              26
#define SMEM_HOST_ADSP          2

#define SCM_64                  (1ull << 30)
#define SCM_SIP                 (2ull << 24)
#define SCM_CALL(service, command) ((uint64_t)(service) << 8 | (command))
#define SCM_PAS_INIT_IMAGE      SCM_CALL(2, 1)
#define SCM_PAS_MEM_SETUP       SCM_CALL(2, 2)
#define SCM_PAS_AUTH_AND_RESET  SCM_CALL(2, 5)
#define SCM_PAS_SHUTDOWN        SCM_CALL(2, 6)
#define SCM_ONE_VALUE           1
#define SCM_THREE_VALUES        3
#define SCM_VALUE_AND_BUFFER    (2 | 2 << 6)
#define SCM_INTERRUPTED         1

#define ELF_PT_LOAD             1
#define MDT_TYPE_HASH           (2u << 24)

struct elf32_phdr {
	uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};

static struct elf32_phdr phdrs[64];
static const char *fw_dir = "/hakios/fw/";      /* iOS 27: the small image's fw/ (make-dsuboot.sh puts adsp.* there); 16.5: /redwood/fw-adsp/ */

/* A line into the kernel's log and the loader's. */
static void say(const char *format, ...) __printflike(1, 2);

static bool say_nothing;        /* set on the way back to the loader: printf there panics (console I/O with interrupts off) */

static void
say(const char *format, ...)
{
	char line[256];
	va_list arguments;

	if (say_nothing) {
		return;
	}

	va_start(arguments, format);
	vsnprintf(line, sizeof(line), format, arguments);
	va_end(arguments);
	printf("%s", line);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, 1000 * 1000);
}

/*
 * The DSP's GLINK interrupt (sm7150.dtsi remoteproc_adsp glink-edge: GIC_SPI 170, rising edge): it rings when it has put
 * something in the FIFO -- a period played and handed back, every 10 ms while the stream runs. Darwin's sound loop
 * looked every 1 ms (~500 wakes a second on an idle phone, 2026-12-09, kern.hakios.wakewho); now it waits for the ring,
 * 10 ms at most (8 periods queued: 80 ms of slack). Without the interrupt the 10 ms look alone keeps it going.
 */
#define ADSP_GLINK_INTID        (32 + 170)
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
static int adsp_ring_chan;
static int adsp_ring_state;             /* 0 not tried, 1 attached, -1 could not be */
static volatile uint32_t adsp_rung;
static uint64_t adsp_rings;

static void
adsp_ring(__unused void *context, __unused uint32_t intid)
{
	adsp_rung = 1;
	adsp_rings++;
	thread_wakeup(&adsp_ring_chan);
}

static void
adsp_ring_wait(uint32_t ms)
{
	uint64_t deadline;

	if (adsp_ring_state == 0) {
		adsp_ring_state = gic_v3_spi_attach(ADSP_GLINK_INTID, true, adsp_ring, NULL) == KERN_SUCCESS ? 1 : -1;
	}
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	assert_wait_deadline(&adsp_ring_chan, THREAD_UNINT, deadline);
	if (adsp_rung) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	} else {
		thread_block(THREAD_CONTINUE_NULL);
	}
	adsp_rung = 0;
}

/*
 * A program left something to send: the driver's thread takes it now, not at its next 10 ms look. The sensors' DSP asks
 * for ~700 file operations one after the other before it has a sensor: up to 10 ms on each were most of its start (12-22).
 */
static void
adsp_ring_self(void)
{
	adsp_rung = 1;
	thread_wakeup(&adsp_ring_chan);
}

/* `rest': the physical address of the arguments from the fourth on, where there are more than four (0: none) */
static int32_t
scm_with(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t rest,
    uint64_t *answer)
{
	uint64_t session = 0;

	uint64_t give_up;

	clock_interval_to_deadline(10, NSEC_PER_SEC, &give_up);
	/* (called again after each interrupt, for up to 10 s: see sm7150_mpss.c's scm) */
	for (int i = 0; i < 100 || mach_absolute_time() < give_up; i++) {
		register uint64_t x0 __asm__("x0") = i == 0 ? function : SCM_INTERRUPTED;
		register uint64_t x1 __asm__("x1") = arguments;
		register uint64_t x2 __asm__("x2") = first;
		register uint64_t x3 __asm__("x3") = second;
		register uint64_t x4 __asm__("x4") = third;
		register uint64_t x5 __asm__("x5") = rest;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;

		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6),
		    "+r" (x7) : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		session = x6;
		if (x0 != SCM_INTERRUPTED) {
			say("adsp: TrustZone %s: returns %d, answer %#llx\n", what, (int32_t)x0, x1);
			*answer = x1;
			return (int32_t)x0;
		}
	}
	say("adsp: TrustZone %s: keeps saying the call was interrupted\n", what);
	return -1;
}

static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	return scm_with(what, function, arguments, first, second, third, 0, answer);
}

static int
fw_read(const char *name, off_t offset, void *buffer, int length, off_t *size)
{
	vfs_context_t context = vfs_context_kernel();
	char path[64];
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	int resid = 0, error;

	{
		/*
		 * iOS 27: the small image's own fw/, read raw as the GPU's and the Bluetooth's firmware are (board/image.c) --
		 * its fw/ directory is under the mount of the firmware container on /hakios/fw, so a path does not reach it
		 */
		extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
		uint64_t whole = 0;
		const uint8_t *data = hakios_image_file("fw", name, &whole, NULL);

		if (data != NULL) {
			if (size != NULL) {
				*size = (off_t)whole;
			}
			if (length > 0) {
				if (offset < 0 || (uint64_t)offset + (uint64_t)length > whole) {
					return EIO;
				}
				memcpy(buffer, data + offset, (size_t)length);
			}
			return 0;
		}
	}
	snprintf(path, sizeof(path), "%s%s", fw_dir, name);
	error = vnode_open(path, FREAD, 0, 0, &vnode, context);
	if (error != 0) {
		return error;
	}
	if (size != NULL) {
		VATTR_INIT(&attributes);
		VATTR_WANTED(&attributes, va_data_size);
		error = vnode_getattr(vnode, &attributes, context);
		*size = (off_t)attributes.va_data_size;
	}
	if (error == 0 && length > 0) {
		error = vn_rdwr(UIO_READ, vnode, (caddr_t)buffer, length, offset, UIO_SYSSPACE, 0, vfs_context_ucred(context),
		    &resid, vfs_context_proc(context));
		if (error == 0 && resid != 0) {
			error = EIO;
		}
	}
	vnode_close(vnode, FREAD, context);
	return error;
}

/* Bytes of the DSP's memory (zeros when data is NULL): a window of at most CHUNK mapped at a time. */
static bool
adsp_write(uint64_t offset, const uint8_t *data, uint64_t length)
{
	while (length != 0) {
		uint64_t phys = ADSP_MEMORY + offset;
		uint64_t base = phys & ~(uint64_t)PAGE_MASK;
		uint64_t n = MIN(length, (uint64_t)CHUNK);
		volatile uint8_t *window;

		n = MIN(n, base + CHUNK - phys);
		window = (volatile uint8_t *)ml_io_map_unmappable((vm_offset_t)base, CHUNK, WIMG_WCOMB);
		if (window == NULL) {
			say("adsp: cannot map %#llx\n", base);
			return false;
		}
		for (uint64_t b = 0; b < n; b++) {
			window[phys - base + b] = data != NULL ? data[b] : 0;
		}
		ml_io_unmap((vm_offset_t)window, CHUNK);
		offset += n;
		length -= n;
		if (data != NULL) {
			data += n;
		}
	}
	return true;
}

static bool
loadable(const struct elf32_phdr *segment)
{
	return segment->type == ELF_PT_LOAD && (segment->flags & (7u << 24)) != MDT_TYPE_HASH && segment->memsz != 0;
}

/* ---- the shared memory (as hakios.mpss_sm7150.c reads it) ---- */

#define SMEM_MEMORY             0x86000000ull
#define SMEM_SIZE               0x200000u

struct smem_ptable_entry {
	uint32_t offset, size, flags;
	uint16_t host0, host1;
	uint32_t cacheline, reserved[7];
};

struct smem_ptable {
	uint8_t magic[4];       /* "$TOC" */
	uint32_t version, num_entries, reserved[5];
	struct smem_ptable_entry entry[];
};

struct smem_partition_header {
	uint8_t magic[4];       /* "$PRT" */
	uint16_t host0, host1;
	uint32_t size, offset_free_uncached, offset_free_cached, reserved[3];
};

struct smem_private_entry {
	uint16_t canary;        /* 0xa5a5 */
	uint16_t item;
	uint32_t size;
	uint16_t padding_data, padding_hdr;
	uint32_t reserved;
};

struct smp2p_smem_item {
	uint32_t magic;         /* "$SMP" */
	uint8_t version;
	uint32_t features : 24;
	uint16_t local_pid, remote_pid, total_entries, valid_entries;
	uint32_t flags;
	struct {
		uint8_t name[16];
		uint32_t value;
	} entries[16];
} __attribute__((packed));

static struct smem_partition_header *part;      /* the partition of hosts 0 and 2, mapped for good */
static uint32_t part_size;
static volatile uint32_t *apcs;

static void
kick(uint32_t bit)
{
	if (apcs != NULL) {
		__asm__ volatile ("dsb sy" ::: "memory");
		apcs[3] = 1u << bit;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

static void *
smem_get(uint16_t item, uint32_t *out_size)
{
	uint32_t cur = sizeof(*part);

	while (cur + sizeof(struct smem_private_entry) <= part->offset_free_uncached &&
	    cur + sizeof(struct smem_private_entry) <= part_size) {
		struct smem_private_entry *e = (struct smem_private_entry *)((uint8_t *)part + cur);

		if (e->canary != 0xa5a5) {
			break;
		}
		if (e->item == item) {
			if (out_size != NULL) {
				*out_size = e->size - e->padding_data;
			}
			return (uint8_t *)part + cur + sizeof(*e) + e->padding_hdr;
		}
		cur += sizeof(*e) + e->padding_hdr + e->size;
	}
	return NULL;
}

static void *
smem_alloc(uint16_t item, uint32_t size)
{
	void *existing = smem_get(item, NULL);
	uint32_t at = part->offset_free_uncached, aligned = (size + 7) & ~7u;
	uint32_t total = (uint32_t)sizeof(struct smem_private_entry) + aligned;
	struct smem_private_entry *e;

	if (existing != NULL) {
		return existing;
	}
	if (at + total > part->offset_free_cached || at + total > part_size) {
		say("adsp: no room in the partition for item %u (%u bytes)\n", item, size);
		return NULL;
	}
	e = (struct smem_private_entry *)((uint8_t *)part + at);
	e->canary = 0xa5a5;
	e->item = item;
	e->size = aligned;
	e->padding_data = (uint16_t)(aligned - size);
	e->padding_hdr = 0;
	e->reserved = 0;
	memset(e + 1, 0, aligned);
	__asm__ volatile ("dsb sy" ::: "memory");
	part->offset_free_uncached = at + total;
	__asm__ volatile ("dsb sy" ::: "memory");
	say("adsp: item %u (%u bytes) made at %#x of the partition\n", item, size, at);
	return e + 1;
}

static bool
smem_map(void)
{
	volatile uint8_t *table_window = (volatile uint8_t *)ml_io_map_unmappable(SMEM_MEMORY + SMEM_SIZE - PAGE_SIZE, PAGE_SIZE,
	    WIMG_WCOMB);
	struct smem_ptable *table = NULL;
	uint64_t phys = 0, base, map_size;
	volatile uint8_t *window;

	if (table_window == NULL) {
		return false;
	}
	if (memcmp((const void *)(table_window + (PAGE_SIZE - 4096)), "$TOC", 4) == 0) {
		table = (struct smem_ptable *)(table_window + (PAGE_SIZE - 4096));
	}
	for (uint32_t i = 0; table != NULL && i < table->num_entries && i < 32; i++) {
		const struct smem_ptable_entry *e = &table->entry[i];

		if (e->size != 0 && ((e->host0 == 0 && e->host1 == SMEM_HOST_ADSP) || (e->host0 == SMEM_HOST_ADSP && e->host1 == 0))) {
			phys = SMEM_MEMORY + e->offset;
			part_size = e->size;
		}
	}
	ml_io_unmap((vm_offset_t)table_window, PAGE_SIZE);
	if (phys == 0) {
		say("adsp: the shared memory has no partition for hosts 0 and %u\n", SMEM_HOST_ADSP);
		return false;
	}
	base = phys & ~(uint64_t)PAGE_MASK;
	map_size = (phys - base + part_size + PAGE_MASK) & ~(uint64_t)PAGE_MASK;
	if (map_size > CHUNK) {
		say("adsp: the partition is %#x bytes: more than this maps (%#x)\n", part_size, CHUNK);
		return false;
	}
	window = (volatile uint8_t *)ml_io_map_unmappable(base, map_size, WIMG_WCOMB);
	apcs = (volatile uint32_t *)ml_io_map_unmappable(0x17c00000, PAGE_SIZE, WIMG_IO);
	if (window == NULL || apcs == NULL) {
		return false;
	}
	part = (struct smem_partition_header *)(window + (phys - base));
	if (memcmp(part->magic, "$PRT", 4) != 0) {
		say("adsp: the partition at %#llx does not begin with $PRT\n", phys);
		part = NULL;
		return false;
	}
	say("adsp: partition of hosts %u and %u at %#llx, %#x bytes, uncached to %#x, cached from %#x\n", part->host0,
	    part->host1, phys, part_size, part->offset_free_uncached, part->offset_free_cached);
	return true;
}

/* ---- step 1: what is there ---- */

static uint64_t image_low = ~0ull, image_high;
static uint32_t segments;
static uint8_t *mdt;
static off_t mdt_size;

static bool
step_look(void)
{
	static const uint16_t items[] = { SMP2P_IN, SMP2P_OUT, 478, 479, 480 };
	vm_offset_t page = 0;
	int error = 0;

	if (!smem_map()) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
		uint32_t size = 0;
		void *p = smem_get(items[i], &size);

		say("adsp: item %u: %s (%u bytes)\n", items[i], p != NULL ? "there" : "not there", size);
	}
	/* the header goes to TrustZone by its physical address: one run of pages */
	if (kmem_alloc_contig(kernel_map, &page, 4 * PAGE_SIZE, PAGE_MASK, 0, 0, KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	mdt = (uint8_t *)page;
	for (int tries = 0; tries < 30; tries++) {
		error = fw_read("adsp.mdt", 0, NULL, 0, &mdt_size);
		if (error != 0 && tries == 0) {
			fw_dir = "/redwood/fw-adsp/";
		} else if (error != 0 && tries == 1) {
			fw_dir = "/private/preboot/redwood/fw-adsp/";
		} else if (error != 0 && tries == 2) {
			fw_dir = "/hakios/fw/";
		} else if (error == 0) {
			break;
		}
		sleep_ms(1000);
	}
	if (error != 0 || mdt_size < 52 + 32 * 2 || mdt_size > 3 * PAGE_SIZE || fw_read("adsp.mdt", 0, mdt, (int)mdt_size, NULL) != 0) {
		say("adsp: no adsp.mdt in %s (error %d, %lld bytes): build with FW_ADSP=<the vendor image's firmware directory>\n",
		    fw_dir, error, (long long)mdt_size);
		return false;
	}
	segments = mdt[44] | mdt[45] << 8;
	if (memcmp(mdt, "\177ELF\1", 5) != 0 || segments < 2 || segments > 64 || mdt_size < 52 + 32 * segments) {
		say("adsp: adsp.mdt is not an ELF32 header with segments (%u)\n", segments);
		return false;
	}
	for (uint32_t i = 0; i < segments; i++) {
		memcpy(&phdrs[i], mdt + 52 + 32 * i, sizeof(struct elf32_phdr));
		if (loadable(&phdrs[i])) {
			char name[24];
			off_t size = 0;

			image_low = MIN(image_low, phdrs[i].paddr);
			image_high = MAX(image_high, (uint64_t)phdrs[i].paddr + phdrs[i].memsz);
			snprintf(name, sizeof(name), "adsp.b%02u", i);
			if (phdrs[i].filesz != 0 && (fw_read(name, 0, NULL, 0, &size) != 0 || size < phdrs[i].filesz)) {
				say("adsp: %s missing or short (%lld bytes, the header says %u)\n", name, (long long)size, phdrs[i].filesz);
				return false;
			}
		}
	}
	say("adsp: firmware in %s: %u segments, %#llx..%#llx (the reserved memory: %#x at %#llx)\n", fw_dir, segments,
	    image_low, image_high, ADSP_MEMORY_SIZE, ADSP_MEMORY);
	return image_high > image_low && image_high - image_low <= ADSP_MEMORY_SIZE;
}

/* ---- step 2: our side of SMP2P and GLINK, before the DSP runs ---- */

static volatile uint32_t *descs;        /* item 478: [0] our tail, [1] our head, [2] its tail (ours to move), [3] its head */
static volatile uint8_t *tx_fifo, *rx_fifo;
#define FIFO_SIZE 16384u

static bool
step_ours(void)
{
	struct smp2p_smem_item *out = smem_alloc(SMP2P_OUT, sizeof(struct smp2p_smem_item));

	descs = smem_alloc(478, 32);
	tx_fifo = smem_alloc(479, FIFO_SIZE);
	if (out == NULL || descs == NULL || tx_fifo == NULL) {
		return false;
	}
	out->magic = 0x504d5324;
	out->local_pid = 0;
	out->remote_pid = SMEM_HOST_ADSP;
	out->total_entries = 16;
	out->valid_entries = 2;
	out->features = 1;              /* SSR ack */
	memcpy(out->entries[0].name, "master-kernel", 14);
	memcpy(out->entries[1].name, "sleepstate", 11);
	__asm__ volatile ("dsb sy" ::: "memory");
	out->version = 1;
	descs[1] = 0;
	descs[2] = 0;
	__asm__ volatile ("dsb sy" ::: "memory");
	say("adsp: our SMP2P item (%u), GLINK's descriptor and our FIFO are in the partition\n", SMP2P_OUT);
	return true;
}

/* ---- step 3: the DSP loaded and started ---- */

static bool dsp_started;

static void
adsp_shutdown(const char *why)
{
	uint64_t answer = 0;

	if (dsp_started) {
		say("adsp: about to ask TrustZone to shut the DSP down (%s)\n", why);
		(void)scm("shutdown", SCM_64 | SCM_SIP | SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_ADSP, 0, 0, &answer);
		(void)hakios_sm7150_aop_send("{class: image, res: load_state, name: adsp, val: off}");
		dsp_started = false;
	}
}

static bool
step_start(void)
{
	static const char *const rails[2] = { "lcx.lvl", "lmx.lvl" };
	static const uint32_t levels[2] = { 384, 384 };
	vm_offset_t chunk = 0;
	uint64_t answer = ~0ull;
	uint32_t loaded = 0;
	int error = EBUSY;

	if (kmem_alloc(kernel_map, &chunk, CHUNK, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	say("adsp: about to vote the rails lcx and lmx (384) and the crypto engine's path\n");
	for (int tries = 0; tries < 20 && error == EBUSY; tries++) {      /* (EBUSY: the modem's thread is in RPMh this moment) */
		error = hakios_rpmh_arc_votes(rails, levels, 2);
		if (error == EBUSY) {
			sleep_ms(50);
		}
	}
	say("adsp: rail votes %d, crypto vote %d, memory vote %d\n", error, hakios_rpmh_crypto_vote(0x3fff),
	    hakios_rpmh_ddr_vote(0x3fff, true));
	say("adsp: the always-on processor told the image is loading: %s\n",
	    hakios_sm7150_aop_send("{class: image, res: load_state, name: adsp, val: on}") ? "acknowledged" : "NOT acknowledged");

	say("adsp: about to ask TrustZone to give up an image it may hold, then to take the header and the place\n");
	(void)scm("give up an old image", SCM_64 | SCM_SIP | SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_ADSP, 0, 0, &answer);
	if (scm("the header", SCM_64 | SCM_SIP | SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_ADSP, kvtophys((vm_offset_t)mdt), 0,
	    &answer) != 0 || answer != 0) {
		say("adsp: TrustZone does not take the header\n");
		return false;
	}
	if (scm("the place", SCM_64 | SCM_SIP | SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_ADSP, ADSP_MEMORY, image_high - image_low,
	    &answer) != 0 || answer != 0) {
		say("adsp: TrustZone does not take the place\n");
		return false;
	}
	say("adsp: about to copy the segments to %#llx\n", ADSP_MEMORY);
	for (uint32_t i = 0; i < segments; i++) {
		const struct elf32_phdr *segment = &phdrs[i];
		char name[24];
		off_t done = 0;

		if (!loadable(segment)) {
			continue;
		}
		snprintf(name, sizeof(name), "adsp.b%02u", i);
		while (done < segment->filesz) {
			int n = (int)MIN((off_t)CHUNK, (off_t)segment->filesz - done);

			if (fw_read(name, done, (void *)chunk, n, NULL) != 0 ||
			    !adsp_write(segment->paddr - image_low + done, (uint8_t *)chunk, (uint64_t)n)) {
				say("adsp: %s could not be copied at %lld\n", name, (long long)done);
				return false;
			}
			done += n;
		}
		if (segment->memsz > segment->filesz && !adsp_write(segment->paddr - image_low + segment->filesz, NULL,
		    segment->memsz - segment->filesz)) {
			return false;
		}
		loaded++;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	say("adsp: %u segments copied; about to ask TrustZone to authenticate and start the DSP\n", loaded);
	if (scm("authenticate and start", SCM_64 | SCM_SIP | SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_ADSP, 0, 0, &answer) != 0 ||
	    answer != 0) {
		say("adsp: TrustZone does not authenticate/start the DSP\n");
		return false;
	}
	dsp_started = true;
	say("adsp: TRUSTZONE HAS AUTHENTICATED AND STARTED THE AUDIO DSP\n");
	kick(KICK_SMP2P);
	return true;
}

/* ---- step 4: what it says ---- */

struct glink_msg {
	uint16_t cmd, param1;
	uint32_t param2;
} __attribute__((packed));

static void
rx_peek(uint32_t tail, void *dst, size_t count)
{
	size_t len = MIN(count, (size_t)(FIFO_SIZE - tail));

	memcpy(dst, (const void *)(rx_fifo + tail), len);
	if (len < count) {
		memcpy((uint8_t *)dst + len, (const void *)rx_fifo, count - len);
	}
}

static void
rx_advance(size_t count)
{
	descs[2] = (descs[2] + (uint32_t)count) % FIFO_SIZE;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static bool
tx(const void *data, size_t len)
{
	uint32_t head = descs[1], tail = descs[0];
	uint32_t room = tail <= head ? FIFO_SIZE - head + tail : tail - head;
	size_t aligned = (len + 7) & ~(size_t)7;

	if (aligned > FIFO_SIZE / 2 || room < aligned + 16) {
		return false;
	}
	for (size_t i = 0; i < aligned; i++) {
		tx_fifo[(head + i) % FIFO_SIZE] = i < len ? ((const uint8_t *)data)[i] : 0;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	descs[1] = (head + (uint32_t)aligned) % FIFO_SIZE;
	kick(KICK_GLINK);
	return true;
}

static uint32_t channels;

/*
 * "glink_ssr" (msm-4.14 glink_ssr.c, upstream qcom_glink_ssr.c): when another remote (the modem) restarts, the DSP is told
 * to clean up its own channels to it ("do cleanup", answered "cleanup done"). Without it the DSP kept talking to the new
 * modem with the old run's intents and the modem asserted (glink_core_intent.c:874 lc_intent != NULL, 12-11).
 */
static struct {
	bool remote_open, open_sent, intent_asked, said_intent;
	uint32_t id, intent_id, intent_size, seq;
	volatile uint32_t pending;      /* 1: a cleanup for "mpss" asked (by the modem's restart), sent from this thread */
	volatile uint32_t done_seq;     /* the last "cleanup done" seen */
} ssr;

/* asked by sm7150_mpss.c before it starts the modem again; waits up to 1 s for the DSP's answer (as Linux does) */
bool hakios_adsp_ssr_cleanup_mpss(void);
bool
hakios_adsp_ssr_cleanup_mpss(void)
{
	uint32_t before = ssr.done_seq;

	if (!ssr.open_sent || ssr.intent_size == 0) {
		return false;
	}
	ssr.pending = 1;
	for (int t = 0; t < 100 && ssr.done_seq == before; t++) {
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	return ssr.done_seq != before;
}

/*
 * Step 5: the one channel spoken on, "apr_audio_svc" (Linux's apr.c: APR packets as GLINK data). Our id for it is the
 * DSP's own (so the two conventions for whose id a data message carries agree). Its receive buffers ("intents") are what
 * we may send into; ours (one, 4096 bytes, reused) is what it sends into.
 */
static struct {
	bool remote_open, open_sent, acked, intent_asked, larger_asked;
	uint16_t id;
	uint32_t intent_id, intent_size;         /* one of the DSP's intents, 0: none yet */
	uint32_t received;
	uint32_t last_token, last_opcode, last_words[8], last_payload;      /* the newest packet received */
	/* a trial's voice stream: its coded packets, given back to it a second later as if they came from the network */
	uint32_t voice_coded, voice_asked, voice_given;
	struct { uint8_t length, bytes[63]; } voice_packet[64];
	uint16_t last_from;                      /* ... and the port it came from: a voice session's handle */
	uint32_t cvp_version;                    /* of the voice path's service, 0: not said */
	bool intent_busy;                        /* sent into, and the DSP has not said it is done with it */
	uint32_t written_done, write_errors, underflows;     /* the stream's events (step 8) */
	uint32_t done_periods;                   /* bit p: period p's buffer is ours again */
	uint32_t read_done, read_errors, read_bytes[8];  /* the capture stream's events (adsp=10): bit p, buffer p is filled */
} apr;

/*
 * sns=1: the sensors' road, first step. The DSP's QRTR channel (IPCRTR, which it opens itself) opened from here too, its
 * HELLO answered, and a lookup of every service sent; each service the DSP announces is said. The sensors run inside
 * this DSP on this SoC (no SLPI): Qualcomm's SEE framework, whose client service is QMI service 400 ("sns_client").
 */
static struct {
	bool remote_open, open_sent, intent_busy, hello_sent, lookup_sent, said_intent;
	uint16_t id;
	uint32_t intent_id, intent_size, remote_node, servers;
	uint32_t in_id[16], in_size[16];        /* the DSP's intents for us on IPCRTR: its id, size (0: an empty slot) */
	bool in_free[16];
	uint32_t asked_at, polls, next_intent;
	uint32_t service[32][4];                /* what the DSP announced: service, instance, node, port */
	uint32_t user_in, user_out, user_dropped, resumes;
} qr;
static uint32_t sns_level;

#define APR_HDR_SIZE        20
#define APR_SVC_CORE        0x03
#define APR_DOMAIN_ADSP     0x04
#define APR_DOMAIN_APPS     0x05
#define AVCS_GET_STATE      0x0001290Cu      /* answered by 0x0001290D: one word, 1 = the audio services are up */
#define AVCS_REGISTER_TOPOLOGIES 0x00012923u    /* address, its map's handle, size: topologies of the maker's own */
#define AVCS_MAP            0x00012924u      /* answered by 0x00012925: the handle */
#define AVCS_LOAD_TOPOLOGY  0x0001296Cu      /* one word, a topology: its modules are brought in */
#define AVCS_GET_FWK        0x0001292Cu      /* answered by 0x0001292D: the framework's versions and its services */

static bool
apr_send(uint32_t opcode, uint32_t token)
{
	struct {
		struct glink_msg msg;           /* TX_DATA: param1 our channel id, param2 the intent used */
		uint32_t chunk, left;
		uint8_t apr[APR_HDR_SIZE];
	} __attribute__((packed)) packet;

	if (apr.intent_id == 0 && apr.intent_size == 0) {
		return false;
	}
	memset(&packet, 0, sizeof(packet));
	packet.msg.cmd = 9;
	packet.msg.param1 = apr.id;
	packet.msg.param2 = apr.intent_id;
	packet.chunk = APR_HDR_SIZE;
	packet.apr[0] = 0x50;                   /* version 0, header of 5 words */
	packet.apr[1] = 0x02;                   /* a command that is answered */
	packet.apr[2] = APR_HDR_SIZE;           /* the packet's size, 16 bits */
	packet.apr[4] = APR_SVC_CORE;           /* from: service, domain, port (16 bits) */
	packet.apr[5] = APR_DOMAIN_APPS;
	packet.apr[8] = APR_SVC_CORE;           /* to */
	packet.apr[9] = APR_DOMAIN_ADSP;
	memcpy(&packet.apr[12], &token, 4);
	memcpy(&packet.apr[16], &opcode, 4);
	say("adsp: APR: sending opcode %#x (token %u) into the DSP's intent %u\n", opcode, token, apr.intent_id);
	return tx(&packet, sizeof(packet));
}

static void
apr_received(const uint8_t *p, uint32_t len)
{
	uint32_t opcode = 0, token = 0, words[8] = { 0 }, header = len >= 1 ? (uint32_t)(p[0] >> 4) * 4 : 0;

	if (len < APR_HDR_SIZE || header < APR_HDR_SIZE || header > len) {
		say("adsp: APR: %u bytes with a header of %u: not a packet\n", len, header);
		return;
	}
	memcpy(&token, p + 12, 4);
	memcpy(&opcode, p + 16, 4);
	memcpy(words, p + header, MIN(len - header, (uint32_t)sizeof(words)));
	apr.received++;
	if (opcode == 0x00010D99u && (token & 0x80000000u)) {      /* a period was played: buffer address (2 words), handle, status */
		apr.written_done++;
		apr.write_errors += words[3] != 0;
		apr.done_periods |= 1u << (token & 7u);
		return;
	}
	if (opcode == 0x00010D9Au && (token & 0x40000000u)) {      /* a capture buffer filled: status, address (2), handle, size */
		apr.read_errors += words[0] != 0;
		apr.read_bytes[token & 7u] = words[4];
		apr.read_done |= 1u << (token & 7u);
		return;
	}
	if (opcode == 0x00010C17u) {                              /* the stream ran dry */
		apr.underflows++;
		return;
	}
	if (opcode == 0x000110E8u && (token & 0x80000000u)) {      /* a write refused outright */
		apr.write_errors++;
		apr.done_periods |= 1u << (token & 7u);
		say("adsp: APR: the write of period %u was refused (status %#x)\n", token & 7u, words[1]);
		return;
	}
	if (opcode == 0x000100BEu) {                              /* "accepted" (the voice services say it): the answer is still to come */
		return;
	}
	if (opcode == 0x00011015u || opcode == 0x00011017u) {     /* a trial's voice stream: a coded packet to send; one wanted from the network */
		if (opcode == 0x00011015u) {
			const uint32_t n = len - header, at = apr.voice_coded++ % 64;

			apr.voice_packet[at].length = n <= sizeof(apr.voice_packet[at].bytes) ? (uint8_t)n : 0;
			memcpy(apr.voice_packet[at].bytes, p + header, apr.voice_packet[at].length);
		} else {
			apr.voice_asked++;
		}
		return;
	}
	apr.last_token = token;
	apr.last_opcode = opcode;
	apr.last_payload = len - header;
	memcpy(&apr.last_from, p + 6, 2);
	memcpy(apr.last_words, words, sizeof(apr.last_words));
	/* (the header's length is the packet's own to say: this DSP answers with 8 words of header, not the 5 we send) */
	say("adsp: APR: RECEIVED opcode %#x token %u, header %u bytes (first word %#x), %u bytes of payload: %#x %#x %#x %#x %#x %#x %#x %#x\n",
	    opcode, token, header, (uint32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24), len - header, words[0], words[1],
	    words[2], words[3], words[4], words[5], words[6], words[7]);
	if (opcode == 0x0001292Du) {                              /* 4 words of version, how many services, 3 words for each */
		for (uint32_t at = header + 20; at + 12 <= len; at += 12) {
			uint32_t service[2];

			memcpy(service, p + at, 8);
			if (service[0] == 0x0b) {
				apr.cvp_version = service[1];
			}
		}
	}
	if (opcode == 0x0001290D) {
		say("adsp: APR: THE AUDIO SERVICES ARE %s\n", words[0] == 1 ? "UP" : "not up yet");
	}
}

/*
 * fastrpc=1: the DSP's FastRPC channel ("fastrpcglink-apps-dsp", which it opens itself) for a program that attaches its
 * processes and serves their files: /dev/hakios-fastrpc. The program does the FastRPC itself (Yofuness/ios-sunfish's
 * phone/wifi/fastrpc.c, MIT, in userland/src/hakios-fastrpc.c); this side only carries its messages, one per write and one
 * per read, and keeps the memory the DSP reads them from: 512 KiB of ours shown to the DSP at 0x8000_0000 through a
 * translating bank on stream 0x1b23, the first of the ADSP's FastRPC streams (Android's adsprpc-smd compute banks
 * 0x1b23-0x1b28). The DSP is given that address with the stream's low bits in bits 32 to 35, as the audio's 0x1b21.
 * The messages pass through queues: GLINK is only ever touched from this driver's own thread (glink_poll).
 */
#define RPC_SID                 0x1b23
#define RPC_IOVA                0x80000000ull
#define RPC_DSP_ADDRESS         (RPC_IOVA | 3ull << 32)
#define RPC_BUF_SIZE            0xc0000u        /* the root's, the sensors' and the audio process's session, 256 KiB each */
#define RPC_MSG_MAX             240
#define RPC_QUEUE               32

struct hakios_fastrpc_info {
	uint64_t dsp_address;           /* where the DSP sees the buffer */
	uint32_t size, state;           /* state: bit 0 the DSP opened its channel, bit 1 we did, bits 8.. its intents for us */
};
struct hakios_fastrpc_copy {
	uint32_t offset, length;
	uint64_t address;               /* the program's */
};
#define HAKIOS_FASTRPC_INFO     _IOR('F', 1, struct hakios_fastrpc_info)
#define HAKIOS_FASTRPC_WRITE    _IOW('F', 2, struct hakios_fastrpc_copy)
#define HAKIOS_FASTRPC_READ     _IOW('F', 3, struct hakios_fastrpc_copy)
struct hakios_fastrpc_heap {
	uint64_t address;               /* physical: the DSP reaches it without the SMMU */
	uint64_t size;
};
#define HAKIOS_FASTRPC_HEAP     _IOR('F', 4, struct hakios_fastrpc_heap)

/*
 * The DSP's audio process ("audiopd", static) loads what is not in the DSP's firmware as libraries, a call's echo canceller
 * among them, and wants for that memory of its own and a session with a file server (Android's `adsprpcd audiopd':
 * FASTRPC_INIT_CREATE_STATIC with 2 MiB). The memory is given away for good: TrustZone takes it from us and gives it to the
 * two owners of dt qcom,adsp-remoteheap-vmid, and nothing here may touch it again.
 * boot-arg audiopd: 0 nothing, 1 the memory kept ready, 2 the program told to start the session at once (the default while calls are on);
 * with 1, sysctl kern.hakios.audiopd=2 and a SIGINFO to the program do it later.
 */
#define RPC_HEAP_SIZE           0x200000u
#define RPC_HEAP_ALIGN          0x100000ull
#define SCM_MP_ASSIGN           SCM_CALL(0xc, 0x16)
#define SCM_ARGS_ASSIGN         (7u | 1u << 4 | 1u << 8 | 1u << 12)     /* seven: a buffer, a value, a buffer, a value, a buffer, two values */
#define VMID_HLOS               3u
#define VMID_LPASS              22u
#define VMID_ADSP_HEAP          37u
#define SCM_PERM_RWX            7u
static uint32_t rpc_audiopd;
static uint64_t rpc_heap;                       /* physical, below 4 GiB as Android's adsp_mem: the DSP's addresses have 32 bits */
extern uint64_t hakios_lowdma_take(size_t bytes, uint8_t **virt);       /* MiniIOSurface.cpp: never cached */
static int rpc_heap_state;                      /* 0 ours, 1 the DSP's, -1 refused */

static struct {
	bool remote_open, open_sent, opened_by_program;
	uint16_t id;
	uint32_t asked_at, polls;                       /* our request for an intent: at which poll (0: none out) */
	uint32_t intent_id[64], intent_size[64];        /* the DSP's intents for us: its id, the size; size 0: an empty slot */
	bool intent_free[64];                           /* free to send into (not sent into, or given back for reuse) */
	uint32_t sent, received, dropped, refused;
} rpc;
static uint32_t rpc_level;
static vm_offset_t rpc_buf;
static struct rpc_msg { uint32_t len; uint8_t b[RPC_MSG_MAX]; } rpc_out[RPC_QUEUE], rpc_in[RPC_QUEUE];
static uint32_t rpc_out_head, rpc_out_tail, rpc_in_head, rpc_in_tail;
static LCK_GRP_DECLARE(rpc_group, "hakios.fastrpc");
static LCK_MTX_DECLARE(rpc_lock, &rpc_group);

static void
rpc_cache(vm_offset_t va, uint32_t len)
{
	for (vm_offset_t a = va & ~(vm_offset_t)63; a < va + len; a += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (a) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
rpc_heap_ready(void)
{
	uint32_t calls = 0;

	PE_parse_boot_argn("voice_call", &calls, sizeof(calls));
	rpc_audiopd = calls != 0 ? 2 : 0;
	PE_parse_boot_argn("audiopd", &rpc_audiopd, sizeof(rpc_audiopd));
	if (rpc_audiopd != 0 && rpc_heap == 0) {
		uint8_t *window = NULL;
		const uint64_t taken = hakios_lowdma_take(RPC_HEAP_SIZE + RPC_HEAP_ALIGN - PAGE_SIZE, &window);

		if (taken == 0) {
			say("adsp: FastRPC: no %u KiB below 4 GiB for the audio process\n", RPC_HEAP_SIZE >> 10);
			return;
		}
		rpc_heap = (taken + RPC_HEAP_ALIGN - 1) & ~(RPC_HEAP_ALIGN - 1);
	}
}

/* The memory taken from us and given to the DSP (Linux's qcom_scm_assign_mem()). Once; true when it is the DSP's. */
static bool
rpc_heap_give(void)
{
	static const uint32_t owners[2] = { VMID_LPASS, VMID_ADSP_HEAP };
	vm_offset_t page = 0;
	uint64_t answer = ~0ull, phys;

	if (rpc_heap_state != 0 || rpc_heap == 0) {
		return rpc_heap_state > 0;
	}
	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	phys = kvtophys(page);
	/* +0: whose it is; +64: the memory; +128: the new owners {who, rights, context (64 bits), its size, -}; +256: arguments 4 to 7 */
	*(uint32_t *)page = VMID_HLOS;
	*(uint64_t *)(page + 64) = rpc_heap;
	*(uint64_t *)(page + 72) = RPC_HEAP_SIZE;
	for (unsigned i = 0; i < 2; i++) {
		*(uint32_t *)(page + 128 + 24 * i) = owners[i];
		*(uint32_t *)(page + 132 + 24 * i) = SCM_PERM_RWX;
	}
	*(uint64_t *)(page + 256) = 4;
	*(uint64_t *)(page + 264) = phys + 128;
	*(uint64_t *)(page + 272) = 48;
	*(uint64_t *)(page + 280) = 0;
	rpc_cache(page, 512);
	rpc_heap_state = scm_with("the audio process's memory given away", SCM_64 | SCM_SIP | SCM_MP_ASSIGN, SCM_ARGS_ASSIGN,
	    phys + 64, 16, phys, phys + 256, &answer) == 0 ? 1 : -1;
	kmem_free(kernel_map, page, PAGE_SIZE);
	return rpc_heap_state > 0;
}

/* A message from the DSP (the driver's thread). */
static void
rpc_received(const uint8_t *p, uint32_t len)
{
	lck_mtx_lock(&rpc_lock);
	rpc.received++;
	if (rpc_in_head - rpc_in_tail >= RPC_QUEUE || len > RPC_MSG_MAX) {
		rpc.dropped++;
	} else {
		struct rpc_msg *m = &rpc_in[rpc_in_head % RPC_QUEUE];

		m->len = len;
		memcpy(m->b, p, len);
		rpc_in_head++;
		wakeup(&rpc_in_head);
	}
	lck_mtx_unlock(&rpc_lock);
}

/* The DSP's intents on the FastRPC channel: offered (5), given back for reuse (14), used up (6). */
static void
rpc_intent(uint32_t cmd, uint32_t id, uint32_t size)
{
	int empty = -1;

	for (int i = 0; i < 64; i++) {
		if (rpc.intent_size[i] != 0 && rpc.intent_id[i] == id) {
			if (cmd == 5) {
				rpc.intent_size[i] = size;
				rpc.intent_free[i] = true;
			} else if (cmd == 14) {
				rpc.intent_free[i] = true;
			} else {
				rpc.intent_size[i] = 0;
				rpc.intent_free[i] = false;
			}
			return;
		}
		if (rpc.intent_size[i] == 0 && empty < 0) {
			empty = i;
		}
	}
	if (cmd == 5) {
		rpc.asked_at = 0;
	}
	if (cmd == 5 && empty >= 0 && size != 0) {
		rpc.intent_id[empty] = id;
		rpc.intent_size[empty] = size;
		rpc.intent_free[empty] = true;
	}
}

/* The driver's thread: the channel opened from here once the DSP has, then what the program wrote, into the DSP's intents. */
static void
rpc_step(void)
{
	if (!rpc_level || !rpc.remote_open) {
		return;
	}
	if (!rpc.open_sent) {
		struct { struct glink_msg msg; char name[24]; } __attribute__((packed)) open;
		struct { struct glink_msg msg; uint32_t pairs[16]; } __attribute__((packed)) intent =
		    { { 5, rpc.id, 8 }, { 512, 201, 512, 202, 512, 203, 512, 204, 512, 205, 512, 206, 512, 207, 512, 208 } };

		memset(&open, 0, sizeof(open));
		open.msg.cmd = 2;
		open.msg.param1 = rpc.id;
		open.msg.param2 = sizeof("fastrpcglink-apps-dsp");
		memcpy(open.name, "fastrpcglink-apps-dsp", sizeof("fastrpcglink-apps-dsp"));
		rpc.open_sent = tx(&open, sizeof(open)) && tx(&intent, sizeof(intent));
		say("adsp: FastRPC: fastrpcglink-apps-dsp opened from here (channel %u), eight intents of 512 bytes: %s\n", rpc.id,
		    rpc.open_sent ? "sent" : "NOT sent");
		return;
	}
	lck_mtx_lock(&rpc_lock);
	rpc.polls++;
	while (rpc_out_tail != rpc_out_head) {
		struct rpc_msg *m = &rpc_out[rpc_out_tail % RPC_QUEUE];
		struct { struct glink_msg msg; uint32_t chunk, left; uint8_t b[RPC_MSG_MAX]; } __attribute__((packed)) packet;
		uint32_t slot = 64;

		for (uint32_t i = 0; i < 64; i++) {
			if (rpc.intent_free[i] && rpc.intent_size[i] >= m->len) {
				slot = i;
				break;
			}
		}
		if (slot == 64) {
			/* none of the DSP's intents free: ask for one (as Linux's glink does), again after ~half a second */
			if (rpc.asked_at == 0 || rpc.polls - rpc.asked_at > 500) {
				struct glink_msg ask = { .cmd = 7, .param1 = rpc.id, .param2 = m->len };

				if (tx(&ask, sizeof(ask))) {
					rpc.asked_at = rpc.polls;
					say("adsp: FastRPC: an intent of %u bytes asked of the DSP\n", m->len);
				}
			}
			break;
		}
		packet.msg.cmd = 9;
		packet.msg.param1 = rpc.id;
		packet.msg.param2 = rpc.intent_id[slot];
		packet.chunk = m->len;
		packet.left = 0;
		memcpy(packet.b, m->b, m->len);
		if (!tx(&packet, 16 + (size_t)m->len)) {
			break;
		}
		rpc.intent_free[slot] = false;
		rpc.sent++;
		rpc_out_tail++;
		wakeup(&rpc_out_tail);
	}
	lck_mtx_unlock(&rpc_lock);
}

static int
rpc_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	int error = 0;

	lck_mtx_lock(&rpc_lock);
	if (rpc.opened_by_program) {
		error = EBUSY;
	} else {
		rpc.opened_by_program = true;
		rpc_in_tail = rpc_in_head;              /* nothing old */
	}
	lck_mtx_unlock(&rpc_lock);
	return error;
}

static int
rpc_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&rpc_lock);
	rpc.opened_by_program = false;
	lck_mtx_unlock(&rpc_lock);
	return 0;
}

static int
rpc_dev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct rpc_msg m;
	int error;

	if (!rpc.remote_open || !rpc.open_sent) {
		return ENOTCONN;
	}
	if (uio_resid(uio) <= 0 || uio_resid(uio) > RPC_MSG_MAX) {
		return EINVAL;
	}
	m.len = (uint32_t)uio_resid(uio);
	if ((error = uiomove((caddr_t)m.b, (int)m.len, uio)) != 0) {
		return error;
	}
	lck_mtx_lock(&rpc_lock);
	if (rpc_out_head - rpc_out_tail >= RPC_QUEUE) {
		rpc.refused++;
		error = EAGAIN;
	} else {
		rpc_out[rpc_out_head % RPC_QUEUE] = m;
		rpc_out_head++;
	}
	lck_mtx_unlock(&rpc_lock);
	if (error == 0) {
		adsp_ring_self();
	}
	return error;
}

/* One message per read; waits up to a second for one (EAGAIN then, or at once with O_NONBLOCK). */
static int
rpc_dev_read(__unused dev_t dev, struct uio *uio, int ioflag)
{
	struct rpc_msg m;
	struct timespec second = { 1, 0 };
	int error = 0;

	lck_mtx_lock(&rpc_lock);
	while (rpc_in_tail == rpc_in_head && error == 0) {
		if (ioflag & IO_NDELAY) {
			error = EAGAIN;
			break;
		}
		error = msleep(&rpc_in_head, (lck_mtx_t *)&rpc_lock, PCATCH, "fastrpc", &second);
		if (error == EWOULDBLOCK) {
			error = EAGAIN;
		}
	}
	if (error == 0) {
		m = rpc_in[rpc_in_tail % RPC_QUEUE];
		rpc_in_tail++;
	}
	lck_mtx_unlock(&rpc_lock);
	if (error != 0) {
		return error;
	}
	return uiomove((caddr_t)m.b, (int)MIN(m.len, (uint32_t)uio_resid(uio)), uio);
}

/*
 * fcntl(F_SETFL) passes O_NONBLOCK and O_ASYNC on as FIONBIO and FIOASYNC, and XNU keeps the new flag even when the
 * device refuses them -- so a refusal only made the call say it failed: hakios-sensors, clearing O_NONBLOCK for its
 * wait, took that for "nothing changed", never set it back, and its every read blocked from then on (its stream loop
 * never came back to what iOS asked for: no gyroscope, 12-08 to 12-18). The reads here go by IO_NDELAY, the flag
 * itself: there is nothing for the device to do but say yes.
 */
static bool
dev_flag_ioctl(u_long cmd)
{
	return cmd == FIONBIO || cmd == FIOASYNC;
}

static int
rpc_dev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
	if (dev_flag_ioctl(cmd)) {
		return 0;
	}
	if (cmd == HAKIOS_FASTRPC_INFO) {
		struct hakios_fastrpc_info *info = (struct hakios_fastrpc_info *)data;
		uint32_t intents = 0;

		if (rpc_buf == 0) {
			vm_offset_t memory = 0;

			if (kmem_alloc_contig(kernel_map, &memory, RPC_BUF_SIZE, PAGE_MASK, 0, 0, KMA_DATA | KMA_ZERO,
			    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
				return ENOMEM;
			}
			if (!hakios_sm7150_smmu_pages(RPC_SID, RPC_IOVA, kvtophys(memory), RPC_BUF_SIZE >> 12)) {
				kmem_free(kernel_map, memory, RPC_BUF_SIZE);
				return ENXIO;
			}
			rpc_buf = memory;
			say("adsp: FastRPC: %u KiB at pa %#llx shown to the DSP as %#llx (stream %#x)\n", RPC_BUF_SIZE >> 10,
			    kvtophys(memory), RPC_DSP_ADDRESS, RPC_SID);
		}
		for (uint32_t i = 0; i < 64; i++) {
			intents += rpc.intent_size[i] != 0;
		}
		info->dsp_address = RPC_DSP_ADDRESS;
		info->size = RPC_BUF_SIZE;
		info->state = (rpc.remote_open ? 1u : 0u) | (rpc.open_sent ? 2u : 0u) | (rpc_audiopd > 1 && rpc_heap != 0 ? 4u : 0u) |
		    intents << 8;
		return 0;
	}
	if (cmd == HAKIOS_FASTRPC_HEAP) {
		struct hakios_fastrpc_heap *heap = (struct hakios_fastrpc_heap *)data;

		if (rpc_audiopd < 2 || !rpc_heap_give()) {
			return ENXIO;
		}
		heap->address = rpc_heap;
		heap->size = RPC_HEAP_SIZE;
		return 0;
	}
	if (cmd == HAKIOS_FASTRPC_WRITE || cmd == HAKIOS_FASTRPC_READ) {
		struct hakios_fastrpc_copy *c = (struct hakios_fastrpc_copy *)data;
		int error;

		if (rpc_buf == 0) {
			return ENXIO;
		}
		if (c->length == 0 || c->offset >= RPC_BUF_SIZE || c->length > RPC_BUF_SIZE - c->offset) {
			return EINVAL;
		}
		if (cmd == HAKIOS_FASTRPC_WRITE) {
			error = copyin((user_addr_t)c->address, (void *)(rpc_buf + c->offset), c->length);
			rpc_cache(rpc_buf + c->offset, c->length);
		} else {
			rpc_cache(rpc_buf + c->offset, c->length);
			error = copyout((const void *)(rpc_buf + c->offset), (user_addr_t)c->address, c->length);
		}
		return error;
	}
	return ENOTTY;
}

static const struct cdevsw rpc_cdevsw = {
	.d_open = rpc_dev_open, .d_close = rpc_dev_close, .d_read = rpc_dev_read, .d_write = rpc_dev_write,
	.d_ioctl = rpc_dev_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
rpc_make_node(void)
{
	static bool made;
	int major;

	if (made || !rpc_level) {
		return;
	}
	made = true;
	rpc_heap_ready();
	major = cdevsw_add(-1, &rpc_cdevsw);
	say("adsp: FastRPC: /dev/hakios-fastrpc %s\n", major >= 0 &&
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "hakios-fastrpc") != NULL ? "made" : "CANNOT BE MADE");
}

/*
 * sns=2: QRTR for a program (/dev/hakios-qrtr): Yofuness/ios-sunfish's sensor client (phone/sensors, MIT; ios-redfin's
 * sensor.c under it) speaks QMI to the sensors' service 400 from client ports 0x40-0x47 of our node. A write is one
 * message { lport, node, port, length } + data; a read gives what came for those ports { lport, node, port, length } +
 * data, waiting up to a second. HAKIOS_QRTR_LOOKUP says where a service the DSP announced lives.
 */
#define QR_MSG_MAX              9216u           /* the DSP's biggest seen: 8880 bytes (Yofuness's cam39) */
#define QR_PORT0                0x40u
#define QR_PORTS                8u
#define QR_QUEUE                16u

struct hakios_qrtr_hdr {
	uint32_t lport, node, port, length;
};
struct hakios_qrtr_lookup {
	uint32_t service, instance, node, port;         /* in: service (and instance, 0: any); out: the rest */
};
#define HAKIOS_QRTR_LOOKUP      _IOWR('Q', 1, struct hakios_qrtr_lookup)

static struct qr_msg { struct hakios_qrtr_hdr h; uint8_t b[QR_MSG_MAX]; } qr_in[QR_QUEUE];
static struct qr_out { struct hakios_qrtr_hdr h; uint8_t b[1024]; } qr_out[QR_QUEUE];
static uint32_t qr_in_head, qr_in_tail, qr_out_head, qr_out_tail;
static bool qr_opened;
static LCK_MTX_DECLARE(qr_lock, &rpc_group);

/* The DSP's intents on IPCRTR: offered (5), given back for reuse (14), used up (6). */
static void
qr_intent(uint32_t cmd, uint32_t id, uint32_t size)
{
	int empty = -1;

	if (cmd == 5) {
		qr.asked_at = 0;
	}
	for (int i = 0; i < 16; i++) {
		if (qr.in_size[i] != 0 && qr.in_id[i] == id) {
			if (cmd == 5) {
				qr.in_size[i] = size;
				qr.in_free[i] = true;
			} else if (cmd == 14) {
				qr.in_free[i] = true;
			} else {
				qr.in_size[i] = 0;
				qr.in_free[i] = false;
			}
			return;
		}
		if (qr.in_size[i] == 0 && empty < 0) {
			empty = i;
		}
	}
	if (cmd == 5 && empty >= 0 && size != 0) {
		qr.in_id[empty] = id;
		qr.in_size[empty] = size;
		qr.in_free[empty] = true;
	}
}

/* A DATA packet for one of the program's ports (the driver's thread). */
static void
qr_to_program(uint32_t lport, uint32_t node, uint32_t port, const uint8_t *p, uint32_t len)
{
	lck_mtx_lock(&qr_lock);
	if (!qr_opened || qr_in_head - qr_in_tail >= QR_QUEUE || len > QR_MSG_MAX) {
		qr.user_dropped++;
	} else {
		struct qr_msg *m = &qr_in[qr_in_head % QR_QUEUE];

		m->h.lport = lport;
		m->h.node = node;
		m->h.port = port;
		m->h.length = len;
		memcpy(m->b, p, len);
		qr_in_head++;
		qr.user_in++;
		wakeup(&qr_in_head);
	}
	lck_mtx_unlock(&qr_lock);
}

static int
qr_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	int error = 0;

	lck_mtx_lock(&qr_lock);
	if (qr_opened) {
		error = EBUSY;
	} else {
		qr_opened = true;
		qr_in_tail = qr_in_head;
	}
	lck_mtx_unlock(&qr_lock);
	return error;
}

static int
qr_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&qr_lock);
	qr_opened = false;
	lck_mtx_unlock(&qr_lock);
	return 0;
}

static int
qr_dev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct qr_out m;
	int error;

	if (!qr.lookup_sent) {
		return ENOTCONN;
	}
	if (uio_resid(uio) < (user_ssize_t)sizeof(m.h) || uio_resid(uio) > (user_ssize_t)sizeof(m)) {
		return EINVAL;
	}
	if ((error = uiomove((caddr_t)&m.h, sizeof(m.h), uio)) != 0) {
		return error;
	}
	if (m.h.lport < QR_PORT0 || m.h.lport >= QR_PORT0 + QR_PORTS || m.h.length != (uint32_t)uio_resid(uio)) {
		return EINVAL;
	}
	if ((error = uiomove((caddr_t)m.b, (int)m.h.length, uio)) != 0) {
		return error;
	}
	lck_mtx_lock(&qr_lock);
	if (qr_out_head - qr_out_tail >= QR_QUEUE) {
		error = EAGAIN;
	} else {
		qr_out[qr_out_head % QR_QUEUE] = m;
		qr_out_head++;
	}
	lck_mtx_unlock(&qr_lock);
	if (error == 0) {
		adsp_ring_self();
	}
	return error;
}

static int
qr_dev_read(__unused dev_t dev, struct uio *uio, int ioflag)
{
	struct timespec second = { 1, 0 };
	struct qr_msg *m;
	int error = 0;

	lck_mtx_lock(&qr_lock);
	while (qr_in_tail == qr_in_head && error == 0) {
		if (ioflag & IO_NDELAY) {
			error = EAGAIN;
			break;
		}
		error = msleep(&qr_in_head, (lck_mtx_t *)&qr_lock, PCATCH, "qrtr", &second);
		if (error == EWOULDBLOCK) {
			error = EAGAIN;
		}
	}
	if (error == 0) {
		m = &qr_in[qr_in_tail % QR_QUEUE];
		if (uio_resid(uio) < (user_ssize_t)(sizeof(m->h) + m->h.length)) {
			error = EMSGSIZE;
		} else {
			error = uiomove((caddr_t)m, (int)(sizeof(m->h) + m->h.length), uio);
		}
		qr_in_tail++;
	}
	lck_mtx_unlock(&qr_lock);
	return error;
}

static int
qr_dev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
	struct hakios_qrtr_lookup *l = (struct hakios_qrtr_lookup *)data;

	if (dev_flag_ioctl(cmd)) {
		return 0;
	}
	if (cmd != HAKIOS_QRTR_LOOKUP) {
		return ENOTTY;
	}
	for (uint32_t i = 0; i < 32; i++) {
		if (qr.service[i][0] == l->service && (l->instance == 0 || qr.service[i][1] == l->instance) &&
		    (qr.service[i][2] | qr.service[i][3]) != 0) {
			l->instance = qr.service[i][1];
			l->node = qr.service[i][2];
			l->port = qr.service[i][3];
			return 0;
		}
	}
	return ENOENT;
}

static const struct cdevsw qr_cdevsw = {
	.d_open = qr_dev_open, .d_close = qr_dev_close, .d_read = qr_dev_read, .d_write = qr_dev_write,
	.d_ioctl = qr_dev_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
qr_make_node(void)
{
	static bool made;
	int major;

	if (made || sns_level < 2) {
		return;
	}
	made = true;
	major = cdevsw_add(-1, &qr_cdevsw);
	say("adsp: QRTR: /dev/hakios-qrtr %s\n", major >= 0 &&
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "hakios-qrtr") != NULL ? "made" : "CANNOT BE MADE");
}

/*
 * sns=2: /dev/hakios-motion, between the sensor client (hakios-sensors --hakios-orient, Yofuness/ios-sunfish's sns_run.c,
 * which writes to its motion device) and backboardd's libhakios (which reads, and sends the samples from HID services
 * locationd takes for CoreMotion). Yofuness's motion.h: a write is a struct motion_sample (32 bytes) or a device-motion
 * report (104); a read gives one, waiting up to a second (0666: backboardd runs as mobile); MOTION_GET_WANT is what iOS asked of each service, which
 * backboardd's side says with MOTION_SET_WANT (ours). Any number may open it; one reader.
 */
struct hk_motion_want {
	uint32_t version, present, clients[8], interval_us[8], interval_set[8];
};
#define HK_MOTION_GET_WANT      _IOR('m', 1, struct hk_motion_want)
#define HK_MOTION_SET_WANT      _IOW('m', 2, struct hk_motion_want)
#define HK_MOTION_MAX           104
#define HK_MOTION_QUEUE         128
static struct { uint32_t len; uint8_t b[HK_MOTION_MAX]; } mo_ring[HK_MOTION_QUEUE];
static uint32_t mo_head, mo_tail, mo_dropped;
/* The proximity sensor says a change once: its newest sample that had to make way, for the next read. Dropped, "far" never
 * came, and iOS kept the screen off as at the ear, the power button only asking the sensor again (mobile-doctor, 12-22). */
#define HK_MOTION_PROXIMITY     14
static uint8_t mo_kept[HK_MOTION_MAX];
static uint32_t mo_kept_len;
static struct hk_motion_want mo_want = { .version = 1 };
static LCK_MTX_DECLARE(mo_lock, &rpc_group);

static int
mo_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static int
mo_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static int
mo_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint8_t b[HK_MOTION_MAX];
	uint32_t len = (uint32_t)uio_resid(uio);
	int error;

	if (len < 32 || len > HK_MOTION_MAX) {
		return EINVAL;
	}
	if ((error = uiomove((caddr_t)b, (int)len, uio)) != 0) {
		return error;
	}
	lck_mtx_lock(&mo_lock);
	if (mo_head - mo_tail >= HK_MOTION_QUEUE) {
		if (*(uint32_t *)(void *)mo_ring[mo_tail % HK_MOTION_QUEUE].b == HK_MOTION_PROXIMITY) {
			mo_kept_len = mo_ring[mo_tail % HK_MOTION_QUEUE].len;
			memcpy(mo_kept, mo_ring[mo_tail % HK_MOTION_QUEUE].b, mo_kept_len);
		}
		mo_tail++;                      /* the oldest goes: a reader that fell behind wants the newest */
		mo_dropped++;
	}
	mo_ring[mo_head % HK_MOTION_QUEUE].len = len;
	memcpy(mo_ring[mo_head % HK_MOTION_QUEUE].b, b, len);
	mo_head++;
	wakeup(&mo_head);
	lck_mtx_unlock(&mo_lock);
	return 0;
}

static int
mo_read(__unused dev_t dev, struct uio *uio, int ioflag)
{
	struct timespec second = { 1, 0 };
	uint8_t b[HK_MOTION_MAX];
	uint32_t len = 0;
	int error = 0;

	lck_mtx_lock(&mo_lock);
	while (mo_tail == mo_head && error == 0) {
		if (ioflag & IO_NDELAY) {
			error = EAGAIN;
			break;
		}
		error = msleep(&mo_head, (lck_mtx_t *)&mo_lock, PCATCH, "motion", &second);
		if (error == EWOULDBLOCK) {
			error = EAGAIN;
		}
	}
	if (error == 0 && mo_kept_len != 0) {   /* (older than all of the queue) */
		len = mo_kept_len;
		memcpy(b, mo_kept, len);
		mo_kept_len = 0;
	} else if (error == 0) {
		len = mo_ring[mo_tail % HK_MOTION_QUEUE].len;
		memcpy(b, mo_ring[mo_tail % HK_MOTION_QUEUE].b, len);
		mo_tail++;
	}
	lck_mtx_unlock(&mo_lock);
	return error != 0 ? error : uiomove((caddr_t)b, (int)MIN(len, (uint32_t)uio_resid(uio)), uio);
}

static int
mo_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
	int error = 0;

	lck_mtx_lock(&mo_lock);
	if (cmd == HK_MOTION_GET_WANT) {
		*(struct hk_motion_want *)data = mo_want;
	} else if (cmd == HK_MOTION_SET_WANT) {
		mo_want = *(struct hk_motion_want *)data;
		mo_want.version = 1;
	} else if (!dev_flag_ioctl(cmd)) {
		error = ENOTTY;
	}
	lck_mtx_unlock(&mo_lock);
	return error;
}

static const struct cdevsw mo_cdevsw = {
	.d_open = mo_open, .d_close = mo_close, .d_read = mo_read, .d_write = mo_write,
	.d_ioctl = mo_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
mo_make_node(void)
{
	static bool made;
	int major;

	if (made || sns_level < 2) {
		return;
	}
	made = true;
	major = cdevsw_add(-1, &mo_cdevsw);
	say("adsp: /dev/hakios-motion %s\n", major >= 0 &&
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-motion") != NULL ? "made" : "CANNOT BE MADE");
}

static void qrtr_received(const uint8_t *p, uint32_t len);

static void
glink_poll_once(void)
{
	static uint8_t data[512];

	for (int iter = 0; iter < 32; iter++) {
		uint32_t head = descs[3], tail = descs[2];
		uint32_t have = head >= tail ? head - tail : FIFO_SIZE - tail + head;
		struct glink_msg msg;

		if (head >= FIFO_SIZE || tail >= FIFO_SIZE || have < sizeof(msg)) {
			return;
		}
		rx_peek(tail, &msg, sizeof(msg));
		if (msg.cmd == 0) {                             /* VERSION */
			struct glink_msg ack = { .cmd = 1, .param1 = 1, .param2 = msg.param2 & 1 };

			say("adsp: GLINK: its version %u, features %#x; acknowledged\n", msg.param1, msg.param2);
			rx_advance(sizeof(msg));
			(void)tx(&ack, sizeof(ack));
		} else if (msg.cmd == 1) {                      /* VERSION_ACK */
			say("adsp: GLINK: it acknowledges our version (%u, features %#x)\n", msg.param1, msg.param2);
			rx_advance(sizeof(msg));
		} else if (msg.cmd == 2) {                      /* OPEN: param1 its channel id, param2 the name's length */
			uint32_t name_len = msg.param2 & 0xffff, packet = ((uint32_t)sizeof(msg) + name_len + 7) & ~7u;
			struct glink_msg ack = { .cmd = 4, .param1 = msg.param1, .param2 = 0 };
			char name[40] = { 0 };

			if (have < packet) {
				return;
			}
			rx_peek((tail + (uint32_t)sizeof(msg)) % FIFO_SIZE, name, MIN(name_len, (uint32_t)sizeof(name) - 1));
			rx_advance(packet);
			channels++;
			say("adsp: GLINK: THE DSP OPENS CHANNEL \"%s\" (its id %u); acknowledged\n", name, msg.param1);
			(void)tx(&ack, sizeof(ack));
			if (strcmp(name, "apr_audio_svc") == 0) {
				apr.remote_open = true;
				apr.id = msg.param1;
			}
			if (strcmp(name, "IPCRTR") == 0) {
				qr.remote_open = true;
				qr.id = msg.param1;
			}
			if (strcmp(name, "glink_ssr") == 0) {
				ssr.remote_open = true;
				ssr.id = msg.param1;
			}
			if (strcmp(name, "fastrpcglink-apps-dsp") == 0) {
				rpc.remote_open = true;
				rpc.id = msg.param1;
			}
		} else if (msg.cmd == 4) {                      /* OPEN_ACK: param1 our id */
			rx_advance(sizeof(msg));
			if (apr.open_sent && msg.param1 == apr.id) {
				apr.acked = true;
				say("adsp: GLINK: the DSP acknowledges our opening of apr_audio_svc\n");
			}
		} else if (msg.cmd == 5) {                      /* INTENT: param1 its channel id, param2 how many; then (size, id) each */
			uint32_t count = msg.param2, packet = ((uint32_t)sizeof(msg) + count * 8 + 7) & ~7u;

			if (count > 64) {
				say("adsp: GLINK: %u intents at once: the queue is out of step; dropped\n", count);
				rx_advance(have);
				return;
			}
			if (have < packet) {
				return;
			}
			for (uint32_t i = 0; i < count; i++) {
				uint32_t pair[2];

				rx_peek((tail + (uint32_t)sizeof(msg) + i * 8) % FIFO_SIZE, pair, sizeof(pair));
				if (msg.param1 == rpc.id && rpc.remote_open) {
					lck_mtx_lock(&rpc_lock);
					rpc_intent(5, pair[1], pair[0]);
					lck_mtx_unlock(&rpc_lock);
				}
				if (msg.param1 == qr.id && qr.remote_open) {
					qr_intent(5, pair[1], pair[0]);
					if (!qr.said_intent) {
						qr.said_intent = true;
						say("adsp: QRTR: the DSP offers an intent of %u bytes on IPCRTR\n", pair[0]);
					}
				}
				if (msg.param1 == ssr.id && ssr.remote_open && pair[0] >= 48 && ssr.intent_size == 0) {
					ssr.intent_size = pair[0];
					ssr.intent_id = pair[1];
				}
				/* (the first it offers has 128 bytes; a larger one, asked for by apr_post, takes its place) */
				if (msg.param1 == apr.id && apr.remote_open && pair[0] >= 64 && pair[0] > apr.intent_size && !apr.intent_busy) {
					apr.intent_size = pair[0];
					apr.intent_id = pair[1];
					say("adsp: GLINK: the DSP offers an intent of %u bytes (id %u) on apr_audio_svc\n", pair[0], pair[1]);
				}
			}
			rx_advance(packet);
		} else if (msg.cmd == 9 || msg.cmd == 12) {     /* TX_DATA: param1 its channel id, param2 our intent; chunk, left; data */
			uint32_t sizes[2], packet;

			if (have < sizeof(msg) + 8) {
				return;
			}
			rx_peek((tail + (uint32_t)sizeof(msg)) % FIFO_SIZE, sizes, sizeof(sizes));
			packet = ((uint32_t)sizeof(msg) + 8 + sizes[0] + 7) & ~7u;
			if (sizes[0] > FIFO_SIZE / 2) {
				say("adsp: GLINK: data of %u bytes: the queue is out of step; dropped\n", sizes[0]);
				rx_advance(have);
				return;
			}
			if (have < packet) {
				return;
			}
			if (msg.param1 == qr.id && qr.remote_open) {
				/* a QRTR packet may come in pieces (cmd 12 continues, `left' bytes still to come): put together here */
				static uint8_t whole[QR_MSG_MAX + 64];
				static uint32_t have_now;
				uint32_t n;

				if (msg.cmd == 9) {
					have_now = 0;
				}
				n = MIN(sizes[0], (uint32_t)sizeof(whole) - have_now);
				rx_peek((tail + (uint32_t)sizeof(msg) + 8) % FIFO_SIZE, whole + have_now, n);
				have_now += n;
				rx_advance(packet);
				if (sizes[1] == 0) {
					struct glink_msg done = { .cmd = 14, .param1 = qr.id, .param2 = msg.param2 };

					(void)tx(&done, sizeof(done));
					qrtr_received(whole, have_now);
					have_now = 0;
				}
			} else if (msg.param1 == rpc.id && rpc.remote_open) {
				struct glink_msg done = { .cmd = 14, .param1 = rpc.id, .param2 = msg.param2 };
				uint32_t n = MIN(sizes[0], (uint32_t)sizeof(data));

				rx_peek((tail + (uint32_t)sizeof(msg) + 8) % FIFO_SIZE, data, n);
				rx_advance(packet);
				(void)tx(&done, sizeof(done));
				rpc_received(data, n);
			} else if (msg.param1 == ssr.id && ssr.remote_open) {
				struct glink_msg done = { .cmd = 14, .param1 = ssr.id, .param2 = msg.param2 };
				uint32_t words[3] = { 0 };     /* cleanup_done_msg: version, response, seq_num */

				rx_peek((tail + (uint32_t)sizeof(msg) + 8) % FIFO_SIZE, words, MIN(sizes[0], (uint32_t)sizeof(words)));
				rx_advance(packet);
				(void)tx(&done, sizeof(done));
				say("adsp: glink_ssr: the DSP's answer %u to cleanup %u\n", words[1], words[2]);
				ssr.done_seq = words[2];
			} else if (msg.param1 == apr.id && apr.remote_open) {
				struct glink_msg done = { .cmd = 14, .param1 = apr.id, .param2 = msg.param2 };    /* RX_DONE, the intent kept */
				uint32_t n = MIN(sizes[0], (uint32_t)sizeof(data));

				rx_peek((tail + (uint32_t)sizeof(msg) + 8) % FIFO_SIZE, data, n);
				rx_advance(packet);
				apr_received(data, n);
				(void)tx(&done, sizeof(done));
			} else {
				rx_advance(packet);
				say("adsp: GLINK: %u bytes of data on its channel %u: not ours, let go\n", sizes[0], msg.param1);
			}
		} else if (msg.cmd == 7) {                      /* RX_INTENT_REQ: param1 its channel id, param2 the size it wants of us */
			bool for_rpc = rpc.remote_open && msg.param1 == rpc.id && msg.param2 <= 512;
			bool for_qr = qr.remote_open && msg.param1 == qr.id && msg.param2 <= QR_MSG_MAX;
			struct glink_msg ack = { .cmd = 8, .param1 = msg.param1, .param2 = msg.param1 == apr.id || for_rpc || for_qr ? 1 : 0 };
			static uint32_t next_intent = 9;

			rx_advance(sizeof(msg));
			if (msg.param1 == apr.id) {     /* granted: the intent itself first (a grant alone gives the DSP nothing to send into) */
				struct { struct glink_msg msg; uint32_t size, id; } __attribute__((packed)) more =
				    { { 5, apr.id, 1 }, MAX(msg.param2, 4096u), next_intent++ };

				(void)tx(&more, sizeof(more));
				say("adsp: GLINK: the DSP asked for an intent of %u bytes: one more given (id %u)\n", msg.param2, more.id);
			} else if (for_qr) {     /* (the sensors' big answers, ~8.9 KB: Yofuness's cam39) */
				struct { struct glink_msg msg; uint32_t size, id; } __attribute__((packed)) more =
				    { { 5, qr.id, 1 }, MAX(msg.param2, 4096u), 400 + qr.next_intent++ };

				(void)tx(&more, sizeof(more));
				say("adsp: QRTR: the DSP asked for an intent of %u bytes: given (id %u)\n", msg.param2, more.id);
			} else if (for_rpc) {
				struct { struct glink_msg msg; uint32_t size, id; } __attribute__((packed)) more =
				    { { 5, rpc.id, 1 }, 512, next_intent++ + 300 };

				(void)tx(&more, sizeof(more));
			}
			(void)tx(&ack, sizeof(ack));
		} else if (msg.cmd == 6 || msg.cmd == 14 || msg.cmd == 8 || msg.cmd == 15 || msg.cmd == 13 || msg.cmd == 3 || msg.cmd == 11) {
			/* done with what we sent (the intent is ours to use again), an intent request's answer, signals, notices, closes */
			if (msg.cmd == 8) {
				say("adsp: GLINK: our request for an intent is %s\n", msg.param2 ? "granted" : "REFUSED");
			}
			if ((msg.cmd == 6 || msg.cmd == 14) && msg.param1 == qr.id && qr.remote_open) {
				qr_intent(msg.cmd, msg.param2, 0);
			}
			if ((msg.cmd == 6 || msg.cmd == 14) && msg.param1 == apr.id) {
				apr.intent_busy = false;
			}
			if (msg.cmd == 6 && ssr.remote_open && msg.param1 == ssr.id) {   /* its intent used up: ask again next time */
				ssr.intent_size = 0;
				ssr.intent_asked = false;
			}
			if ((msg.cmd == 6 || msg.cmd == 14) && rpc.remote_open && msg.param1 == rpc.id) {
				lck_mtx_lock(&rpc_lock);
				rpc_intent(msg.cmd, msg.param2, 0);
				lck_mtx_unlock(&rpc_lock);
			}
			if (msg.cmd == 6 && msg.param1 == apr.id) {     /* done WITHOUT reuse: that intent is gone, the next offer is taken */
				apr.intent_size = 0;
				apr.intent_asked = apr.larger_asked = false;
			}
			rx_advance(sizeof(msg));
		} else {
			say("adsp: GLINK: command %u (%u, %#x) with %u bytes waiting: unknown, queue dropped\n", msg.cmd, msg.param1,
			    msg.param2, have);
			rx_advance(have);
		}
	}
}

/* Our half of apr_audio_svc, one thing a pass; then the two questions. */
/* Every poll also moves the FastRPC queues (fastrpc=1). */
static void
glink_poll(void)
{
	glink_poll_once();
	rpc_make_node();
	qr_make_node();
	mo_make_node();
	rpc_step();
}

/* ---- QRTR on IPCRTR (sns=1) ---- */

struct qrtr_hdr {
	uint32_t version, type, src_node, src_port, confirm_rx, size, dst_node, dst_port;
} __attribute__((packed));

#define QRTR_HELLO              2
#define QRTR_NEW_SERVER         4
#define QRTR_NEW_LOOKUP         10
#define QRTR_CTRL_PORT          0xfffffffeu
#define QRTR_OUR_NODE           1               /* the application processors, as the modem driver names them */

static bool
qrtr_send(uint32_t type, uint32_t dst_node, uint32_t dst_port, uint32_t src_port, const void *body, uint32_t len)
{
	static struct {
		struct glink_msg msg;
		uint32_t chunk, left;
		struct qrtr_hdr q;
		uint8_t body[1024];
	} __attribute__((packed)) packet;
	uint32_t size = (uint32_t)sizeof(struct qrtr_hdr) + ((len + 3) & ~3u);
	int slot = -1;

	if (len > sizeof(packet.body)) {
		return false;
	}
	for (int i = 0; i < 16; i++) {
		if (qr.in_free[i] && qr.in_size[i] >= size) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		/* none of the DSP's intents free or big enough: ask for one (it offers 128 bytes), again after ~half a second */
		if (qr.asked_at == 0 || qr.polls - qr.asked_at > 500) {
			struct glink_msg ask = { .cmd = 7, .param1 = qr.id, .param2 = size };

			if (tx(&ask, sizeof(ask))) {
				qr.asked_at = qr.polls ? qr.polls : 1;
			}
		}
		return false;
	}
	memset(&packet, 0, sizeof(packet));
	packet.msg.cmd = 9;
	packet.msg.param1 = qr.id;
	packet.msg.param2 = qr.in_id[slot];
	packet.chunk = size;
	packet.q.version = 1;
	packet.q.type = type;
	packet.q.src_node = QRTR_OUR_NODE;
	packet.q.src_port = src_port;
	packet.q.size = len;
	packet.q.dst_node = dst_node;
	packet.q.dst_port = dst_port;
	memcpy(packet.body, body, len);
	if (!tx(&packet, 16 + (size_t)size)) {
		return false;
	}
	qr.in_free[slot] = false;
	return true;
}

static void
qrtr_received(const uint8_t *p, uint32_t len)
{
	struct qrtr_hdr q;
	uint32_t cmd = 0, w[4] = { 0 };

	if (len < sizeof(q)) {
		return;
	}
	memcpy(&q, p, sizeof(q));
	if (len >= sizeof(q) + 4) {
		memcpy(&cmd, p + sizeof(q), 4);
		memcpy(w, p + sizeof(q) + 4, MIN(len - (uint32_t)sizeof(q) - 4, (uint32_t)sizeof(w)));
	}
	if (q.type == QRTR_HELLO) {
		qr.remote_node = q.src_node;
		say("adsp: QRTR: HELLO from node %u\n", q.src_node);
	} else if (q.type == QRTR_NEW_SERVER) {
		for (uint32_t i = 0; i < 32; i++) {
			if (qr.service[i][0] == 0 || (qr.service[i][0] == w[0] && qr.service[i][1] == w[1])) {
				memcpy(qr.service[i], w, sizeof(qr.service[i]));
				break;
			}
		}
		qr.servers++;
		/* (service, instance, node, port) */
		say("adsp: QRTR: SERVICE %u (instance %#x) at node %u port %u%s\n", w[0], w[1], w[2], w[3],
		    w[0] == 400 ? ": THE SENSORS' CLIENT (sns_client)" : w[0] == 64 ? ": servreg locator" : w[0] == 66 ? ": servreg notifier" : "");
	} else if (q.type != 1) {
		/* control: (cmd, then service, instance, node, port for the server/lookup ones) */
		say("adsp: QRTR: control %u from %u:%#x: %u %u %#x %u %#x\n", q.type, q.src_node, q.src_port, cmd, w[0], w[1], w[2], w[3]);
	} else if (q.dst_port >= QR_PORT0 && q.dst_port < QR_PORT0 + QR_PORTS) {
		qr_to_program(q.dst_port, q.src_node, q.src_port, p + sizeof(q), MIN(q.size, len - (uint32_t)sizeof(q)));
		if (q.confirm_rx) {     /* the sender waits for this before it sends more to that port */
			uint32_t resume[5] = { 7, QRTR_OUR_NODE, q.dst_port, 0, 0 };

			qr.resumes += qrtr_send(7, q.src_node, QRTR_CTRL_PORT, QRTR_CTRL_PORT, resume, sizeof(resume)) ? 1 : 0;
		}
	} else {
		say("adsp: QRTR: data from %u:%#x to port %#x, %u bytes%s: no one's\n", q.src_node, q.src_port, q.dst_port, q.size,
		    q.confirm_rx ? " (wants a RESUME_TX)" : "");
	}
}

static void
qrtr_step(void)
{
	if (!sns_level || !qr.remote_open) {
		return;
	}
	qr.polls++;
	if (qr.lookup_sent) {
		lck_mtx_lock(&qr_lock);
		while (qr_out_tail != qr_out_head) {
			struct qr_out *m = &qr_out[qr_out_tail % QR_QUEUE];

			if (!qrtr_send(1, m->h.node, m->h.port, m->h.lport, m->b, m->h.length)) {
				break;
			}
			qr_out_tail++;
			qr.user_out++;
		}
		lck_mtx_unlock(&qr_lock);
	}
	if (!qr.open_sent) {
		struct { struct glink_msg msg; char name[8]; } __attribute__((packed)) open;
		struct { struct glink_msg msg; uint32_t pairs[8]; } __attribute__((packed)) intent =
		    { { 5, qr.id, 4 }, { 4096, 101, 4096, 102, 4096, 103, 4096, 104 } };

		memset(&open, 0, sizeof(open));
		open.msg.cmd = 2;
		open.msg.param1 = qr.id;
		open.msg.param2 = sizeof("IPCRTR");
		memcpy(open.name, "IPCRTR", sizeof("IPCRTR"));
		qr.open_sent = tx(&open, sizeof(open)) && tx(&intent, sizeof(intent));
		say("adsp: QRTR: IPCRTR opened from here (channel %u), four intents offered: %s\n", qr.id, qr.open_sent ? "sent" : "NOT sent");
		return;
	}
	if (qr.remote_node != 0 && !qr.hello_sent) {
		uint32_t hello[5] = { QRTR_HELLO, 0, 0, 0, 0 };        /* a control packet's body is always 20 bytes (Linux's qrtr_ctrl_pkt) */

		qr.hello_sent = qrtr_send(QRTR_HELLO, qr.remote_node, QRTR_CTRL_PORT, QRTR_CTRL_PORT, hello, sizeof(hello));
		if (qr.hello_sent) {
			say("adsp: QRTR: our HELLO sent to node %u\n", qr.remote_node);
		}
	} else if (qr.hello_sent && !qr.lookup_sent) {
		uint32_t lookup[5] = { QRTR_NEW_LOOKUP, 0, 0, 0, 0 };   /* every service, every instance */

		qr.lookup_sent = qrtr_send(QRTR_NEW_LOOKUP, qr.remote_node, QRTR_CTRL_PORT, QRTR_CTRL_PORT, lookup, sizeof(lookup));
		if (qr.lookup_sent) {
			say("adsp: QRTR: a lookup of every service sent\n");
		}
	}
}

static void
ssr_step(void)
{
	if (ssr.remote_open && !ssr.open_sent) {
		struct {
			struct glink_msg msg;
			char name[16];
		} __attribute__((packed)) open;
		struct {
			struct glink_msg msg;
			uint32_t pairs[2];
		} __attribute__((packed)) intent = { { 5, ssr.id, 1 }, { 64, 1 } };

		memset(&open, 0, sizeof(open));
		open.msg.cmd = 2;
		open.msg.param1 = ssr.id;
		open.msg.param2 = sizeof("glink_ssr");
		memcpy(open.name, "glink_ssr", sizeof("glink_ssr"));
		ssr.open_sent = tx(&open, sizeof(open)) && tx(&intent, sizeof(intent));
		say("adsp: glink_ssr: opened from here as channel %u: %s\n", ssr.id, ssr.open_sent ? "sent" : "NOT sent");
		return;
	}
	/* the DSP offers no intent on it unprompted: one asked for (RX_INTENT_REQ), as for apr_audio_svc */
	if (ssr.open_sent && ssr.intent_size == 0 && !ssr.intent_asked) {
		struct glink_msg ask = { .cmd = 7, .param1 = ssr.id, .param2 = 48 };   /* do_cleanup_msg: 48 bytes */

		ssr.intent_asked = tx(&ask, sizeof(ask));
		return;
	}
	if (ssr.intent_size != 0 && !ssr.said_intent) {
		ssr.said_intent = true;
		say("adsp: glink_ssr: the DSP offers an intent of %u bytes (id %u)\n", ssr.intent_size, ssr.intent_id);
	}
	if (ssr.pending && ssr.intent_size != 0) {
		struct {
			struct glink_msg msg;           /* TX_DATA: param1 the channel, param2 the DSP's intent */
			uint32_t chunk, left;
			uint32_t version, command, seq_num, name_len;
			char name[32];
		} __attribute__((packed)) packet;

		memset(&packet, 0, sizeof(packet));
		packet.msg.cmd = 9;
		packet.msg.param1 = ssr.id;
		packet.msg.param2 = ssr.intent_id;
		packet.chunk = 48;
		packet.command = 0;                     /* GLINK_SSR_DO_CLEANUP */
		packet.seq_num = ++ssr.seq;
		packet.name_len = 4;
		memcpy(packet.name, "mpss", 4);         /* sdmmagpie.dtsi: the modem's qcom,glink-label */
		ssr.pending = 0;
		say("adsp: glink_ssr: telling the DSP the modem restarts (cleanup %u): %s\n", ssr.seq,
		    tx(&packet, sizeof(packet)) ? "sent" : "NOT sent");
	}
}

static void
apr_step(uint32_t steps)
{
	static uint32_t asked, waited;

	ssr_step();

	if (steps < 5 || !apr.remote_open) {
		return;
	}
	if (!apr.open_sent) {
		struct {
			struct glink_msg msg;
			char name[16];
		} __attribute__((packed)) open;
		/*
		 * INTENT: param1 our channel id, param2 how many; (size, id) each. Eight, not one: with the speaker's events
		 * coming 100 times a second, an answer met the one intent still in use, the DSP asked for another, and the
		 * answer was never seen (the microphone's ADM open, logs/235410-run.log: 3 s lost, a path left open).
		 */
		struct {
			struct glink_msg msg;
			uint32_t pairs[16];
		} __attribute__((packed)) intent = { { 5, apr.id, 8 }, { 4096, 1, 4096, 2, 4096, 3, 4096, 4, 4096, 5, 4096, 6, 4096, 7,
		    4096, 8 } };

		memset(&open, 0, sizeof(open));
		open.msg.cmd = 2;
		open.msg.param1 = apr.id;
		open.msg.param2 = sizeof("apr_audio_svc");
		memcpy(open.name, "apr_audio_svc", sizeof("apr_audio_svc"));
		apr.open_sent = tx(&open, sizeof(open)) && tx(&intent, sizeof(intent));
		say("adsp: GLINK: apr_audio_svc opened from here as channel %u, eight intents of 4096 bytes offered: %s\n", apr.id,
		    apr.open_sent ? "sent" : "NOT sent");
		return;
	}
	if (!apr.acked) {
		return;
	}
	if (apr.intent_size == 0) {
		if (!apr.intent_asked && ++waited > 10) {       /* half a second without an offer: ask for one */
			struct glink_msg ask = { .cmd = 7, .param1 = apr.id, .param2 = 256 };

			apr.intent_asked = tx(&ask, sizeof(ask));
			say("adsp: GLINK: no intent offered on apr_audio_svc; one of 256 bytes asked for\n");
		}
		return;
	}
	if (asked == 0) {
		asked = apr_send(AVCS_GET_STATE, 1) ? 1 : 0;
	} else if (asked == 1 && apr.received >= 1) {
		asked = apr_send(AVCS_GET_FWK, 2) ? 2 : 1;
	}
}

/* ---- step 6: the port the amplifiers listen on, running; nothing played, the amplifiers left in reset ---- */

#define APR_SVC_AFE             0x04
#define APR_BASIC_RESULT        0x000110E8u     /* payload: the opcode answered, its status (0 = done) */
#define AFE_SVC_SET_PARAM       0x000100F3u
#define AFE_PORT_SET_PARAM_V2   0x000100EFu
#define AFE_PORT_START          0x000100E5u
#define AFE_PORT_STOP           0x000100E6u
#define AFE_HW_VOTE             0x000100F4u     /* answered by 0x000100F5: a handle */
#define AFE_HW_DEVOTE           0x000100F6u
#define AFE_PORT_SEC_MI2S_RX    0x1002
#define AFE_CLK_SEC_MI2S_IBIT   0x102
#define LPI_PA                  0x62b40000ul    /* LPASS's own pin controller: gpio n at + 0x1000 * n */

#define APR_PAYLOAD_MAX         200             /* with the header still inside the DSP's intent of 256 */

/* One APR packet sent with `token' (the DSP's one intent is waited for: one packet in it at a time). */
static bool
apr_post(uint8_t service, uint16_t port, uint32_t token, uint32_t opcode, const void *payload, uint16_t len)
{
	struct {
		struct glink_msg msg;
		uint32_t chunk, left;
		uint8_t apr[APR_HDR_SIZE + APR_PAYLOAD_MAX];
	} __attribute__((packed)) packet;
	uint16_t size = (uint16_t)(APR_HDR_SIZE + len);

	if (len > APR_PAYLOAD_MAX) {
		return false;
	}
	for (int waited = 0; (apr.intent_size == 0 || apr.intent_busy) && waited < 400; waited++) {
		if (apr.intent_size == 0 && !apr.intent_asked && waited == 20) {
			struct glink_msg ask = { .cmd = 7, .param1 = apr.id, .param2 = 256 };

			apr.intent_asked = tx(&ask, sizeof(ask));
		}
		sleep_ms(1);
		glink_poll();
	}
	if (apr.intent_size != 0 && !apr.intent_busy && size > apr.intent_size && !apr.larger_asked) {
		struct glink_msg ask = { .cmd = 7, .param1 = apr.id, .param2 = 256 };

		apr.larger_asked = tx(&ask, sizeof(ask));       /* once: it stays ours, as the first did */
		for (int waited = 0; size > apr.intent_size && waited < 200; waited++) {
			sleep_ms(1);
			glink_poll();
		}
	}
	if (apr.intent_size == 0 || apr.intent_busy || size > apr.intent_size) {
		say("adsp: APR: no intent of the DSP's free for %u bytes (it offers %u, %s)\n", size, apr.intent_size,
		    apr.intent_busy ? "still in use" : "not in use");
		return false;
	}
	memset(&packet, 0, sizeof(packet));
	packet.msg.cmd = 9;
	packet.msg.param1 = apr.id;
	packet.msg.param2 = apr.intent_id;
	packet.chunk = size;
	packet.apr[0] = 0x50;
	packet.apr[1] = opcode == 0x00011016u ? 0x00 /* an event */ : 0x02;
	memcpy(&packet.apr[2], &size, 2);
	packet.apr[4] = service;
	packet.apr[5] = APR_DOMAIN_APPS;
	if (service == 0x07) {                  /* a stream's packets come from its own port, as they go to it */
		memcpy(&packet.apr[6], &port, 2);
	}
	packet.apr[8] = service;
	packet.apr[9] = APR_DOMAIN_ADSP;
	memcpy(&packet.apr[10], &port, 2);
	memcpy(&packet.apr[12], &token, 4);
	memcpy(&packet.apr[16], &opcode, 4);
	if (len != 0) {
		memcpy(&packet.apr[APR_HDR_SIZE], payload, len);
	}
	apr.intent_busy = true;
	if (!tx(&packet, 16 + (size_t)size)) {
		apr.intent_busy = false;
		say("adsp: APR: opcode %#x could not be put into the FIFO\n", opcode);
		return false;
	}
	return true;
}

/* One APR command and its answer (3 s at most); the answer is in apr.last_*. */
static bool
apr_call(uint8_t service, uint16_t port, uint32_t opcode, const void *payload, uint16_t len)
{
	static uint32_t token = 0x100;

	token++;
	apr.last_token = 0;
	if (!apr_post(service, port, token, opcode, payload, len)) {
		return false;
	}
	for (int waited = 0; waited < 3000; waited++) {
		sleep_ms(1);
		glink_poll();
		if (apr.last_token == token) {
			return true;
		}
	}
	say("adsp: APR: NO ANSWER to opcode %#x (service %u, port %#x) in 3 s\n", opcode, service, port);
	return false;
}

/* ... and one that is answered by the basic result: true when its status is 0. */
static bool
afe_do(const char *what, uint16_t port, uint32_t opcode, const void *payload, uint16_t len)
{
	bool answered = apr_call(APR_SVC_AFE, port, opcode, payload, len);
	bool ok = answered && apr.last_opcode == APR_BASIC_RESULT && apr.last_words[0] == opcode && apr.last_words[1] == 0;

	say("adsp: AFE: %s: %s (answer %#x: %#x, status %#x)\n", what, ok ? "done" : answered ? "REFUSED" : "no answer",
	    apr.last_opcode, apr.last_words[0], apr.last_words[1]);
	return ok;
}

static bool
afe_clock(bool enable)
{
	/* in band: the payload's size, then no address and no memory handle; module, parameter, size; the clock */
	uint32_t body[12] = { 32, 0, 0, 0, 0x0001028F, 0x00010290, 20, 1 /* version */, AFE_CLK_SEC_MI2S_IBIT,
		              48000 * 16 * 2, 1 /* attribute 1 (couple no), root 0 */, enable };

	return afe_do(enable ? "the bit clock of the secondary I2S, 1.536 MHz, on" : "the bit clock off", 0, AFE_SVC_SET_PARAM, body,
	    sizeof(body));
}

/* ---- step 8: a tone. The first thing here that can be heard. ---- */

#define APR_SVC_ASM             0x07
#define APR_SVC_ADM             0x08
#define ASM_MAP                 0x00010D92u     /* answered by 0x00010D93: the handle */
#define ASM_UNMAP               0x00010D94u
#define ASM_OPEN_WRITE          0x00010DB3u
#define ASM_FORMAT              0x00010D98u
#define ASM_RUN                 0x00010DAAu
#define ASM_PAUSE               0x00010BD3u
#define ASM_WRITE               0x00010DABu     /* its event when played: 0x00010D99 */
#define ASM_CLOSE               0x00010BCDu
#define ADM_OPEN                0x00010326u     /* answered by 0x00010329: status, the device path's id */
#define ADM_CLOSE               0x00010327u
#define ADM_ROUTE               0x00010325u
#define STREAM_PORT             0x0101          /* session 1, stream 1 */
#define PERIODS                 8
#define PERIOD_FRAMES           480             /* 10 ms at 48 kHz */
#define PERIOD_BYTES            (PERIOD_FRAMES * 4)
#define PERIOD_STRIDE           0x1000
#define TONE_SID                0x1b21          /* the audio stream of the application processors' SMMU (qcom,msm-audio-ion) */
#define TONE_IOVA               0xa0000000ull
#define TONE_DSP_ADDRESS        (TONE_IOVA | 1ull << 32)        /* the stream's low four bits in bits 32 to 35 */

static bool
basic_ok(const char *what, uint8_t service, uint16_t port, uint32_t opcode, const void *payload, uint16_t len)
{
	bool answered = apr_call(service, port, opcode, payload, len);
	bool ok = answered && apr.last_opcode == APR_BASIC_RESULT && apr.last_words[0] == opcode && apr.last_words[1] == 0;

	say("adsp: stream: %s: %s (answer %#x: %#x, status %#x)\n", what, ok ? "done" : answered ? "REFUSED" : "no answer",
	    apr.last_opcode, apr.last_words[0], apr.last_words[1]);
	return ok;
}

/*
 * The DSP's voice engine (CVD), which carries a phone call between the modem and the speaker and microphone without this
 * processor. Three services: the manager (MVM), the stream (CVS), the path to the ports (CVP). Messages as in Google's
 * kernel for this phone (techpack/audio/4.0, dsp/q6voice.c and q6voice.h), whose call path is "voicemmode1-call".
 *
 * A call (kern.hakios.voice_call=1): the modem says when one carries sound (iokit/coachz_bb_voice.h); then the microphone's
 * port is brought up as for a recording, the path made and attached in Android's order (voc_start_voice_call), the
 * amplifiers turned down to kern.hakios.voice_volume, of the two the one not in use muted: the bottom one while iOS's route is the earpiece
 * (kern.hakios.voice_speaker). No calibration:
 * no echo cancelling. What was done and answered: kern.hakios.voice.
 * kern.hakios.voice_check=N, a look without a call: 1 its version, 2 also the two sessions Android opens (passive ones, the
 * modem has the say; kept, as Android keeps them), 3 also a path to our ports, configured and closed again, never enabled,
 * 4 all of a call's start, the amplifiers muted, for 3 s, and its end.
 */
#define APR_SVC_MVM             0x09
#define APR_SVC_CVS             0x0a
#define APR_SVC_CVP             0x0b
#define CVD_GET_VERSION         0x00011378u     /* answered by 0x00011379: a string of 31 bytes */
#define MVM_CREATE_PASSIVE      0x000110FFu
#define CVS_CREATE_PASSIVE      0x00011140u
#define CVP_CREATE_V2           0x000112BFu
#define CVP_CREATE_V3           0x00013169u     /* the same payload; from version 2.2 on */
#define CVP_TOPOLOGY_COMMIT     0x00013198u     /* from version 2.3 on */
#define CVP_DEVICE_CHANNELS     0x00013199u     /* before version 2 of its service: how many channels each way */
#define CVP_ENABLE              0x000100C6u
#define VOICE_SET_PARAM_V2      0x0001133Du
#define VOICE_SET_PARAM_V3      0x00013245u
#define VOLUME_MUTE             0x0001138Bu
#define MVM_DUAL_CONTROL        0x00011327u
#define MVM_ATTACH_PATH         0x0001123Eu
#define MVM_DETACH_PATH         0x0001123Fu
#define MVM_START               0x00011190u
#define MVM_STOP                0x00011192u
#define VOICE_MODULE_GENERIC    0x0001316Eu
#define VOICE_MODULE_MFC        0x00010912u     /* rate, channels, format converter */
#define TOPOLOGY_NONE           0x00010F70u
#define TOPOLOGY_RX_DEFAULT     0x00010F77u
/*
 * Slot 0, Stereo1's left, alone: what Android has for a single microphone ("handset-mic": TERT_TDM_TX_0 Channels = One), and
 * all Darwin is given. With slot 1 too, the call's path has two channels in and TOPOLOGY_NONE, which nothing makes one of:
 * the other side heard nothing (the first call, 12-23). Android has two only with a two-microphone topology (calibrated).
 */
#define MIC_CHANNELS            1
#define CHANNEL_MONO            3               /* PCM_CHANNEL_FC, the place of a single channel */
#define VOICE_DESTROY           0x0001003Cu
#define VOICE_SESSION           "11C05000"      /* VoiceMMode1 */

static struct {
	uint16_t mvm, cvs;                      /* the sessions' handles, 0: none */
	char version[32];
	uint16_t cvp;                           /* a call's path */
	bool attached, started, running, failed;
	bool quiet;                             /* a trial: the amplifiers muted */
	bool ears;                              /* the path ends at the headphones' port, not the speakers' */
	bool tuned;                             /* the path has the maker's topology and settings */
	bool at_muted;                          /* what the DSP was last told of the mute button */
	bool loud_set;                          /* the amplifiers' volumes are a call's; what they were: */
	int before[2];
	int at_volume, at_speaker;
	uint32_t sleep_before;
	uint32_t calls, failures;
} voice;
static volatile bool voice_wanted;              /* the modem: a call wants sound */
static volatile uint32_t voice_states;          /* its calls' states, a byte each */
static volatile bool voice_muted;               /* iOS's mute button, for the call that runs */
static uint32_t voice_call_on;                  /* boot-arg and sysctl voice_call */
static int voice_volume = -14, voice_speaker = -1;
static int voice_ears = 1;                      /* sysctl voice_ears: a call goes to the headphones when iOS's route is them */
/*
 * What the next call does to the microphone. 0x10F70: nothing, the default: with an echo canceller the other side heard nothing at
 * all (two calls on 2026-12-23: the maker's, 0, and the DSP's own, 0x10F71; every command and nearly every setting was taken, the
 * microphone ran and was not muted). 0: the maker's (fw/voice-tx.hvt), a library that the DSP's audio process loads
 * (smecns_v2_module.so.1), so only where that process is served its files (audiopd): without them the path's commit is refused
 * (0x1) and its handle not given back (0x8).
 */
static uint32_t voice_tx_topology = TOPOLOGY_NONE;
static uint32_t voice_rate = 8000;              /* whose settings the microphone's processing gets: 8000, or 16000 for a wideband call */
static volatile uint32_t voice_check_wanted;
static char voice_said[1536];

/* (a session's creation is answered by the basic result; the session's handle is the port it comes from) */
static void
voice_note(const char *what, bool answered)
{
	size_t n = strlen(voice_said);

	if (n > sizeof(voice_said) - 96) {
		return;
	}
	if (!answered) {
		(void)snprintf(voice_said + n, sizeof(voice_said) - n, "; %s: NO ANSWER", what);
	} else if (apr.last_opcode == APR_BASIC_RESULT && apr.last_words[1] == 0) {
		(void)snprintf(voice_said + n, sizeof(voice_said) - n, "; %s ok", what);
	} else {
		(void)snprintf(voice_said + n, sizeof(voice_said) - n, "; %s: REFUSED (%#x: %#x, %#x)", what, apr.last_opcode,
		    apr.last_words[0], apr.last_words[1]);
	}
}

/* A voice command done: its answer's port in *handle where one is wanted. */
static bool
voice_do(const char *what, uint8_t service, uint16_t port, uint32_t opcode, const void *payload, uint16_t len, uint16_t *handle)
{
	bool answered = apr_call(service, port, opcode, payload, len);
	bool ok = answered && apr.last_opcode == APR_BASIC_RESULT && apr.last_words[0] == opcode && apr.last_words[1] == 0;

	voice_note(what, answered);
	if (ok && handle != NULL) {
		*handle = apr.last_from;
	}
	return ok;
}

static bool
voice_sessions(void)
{
	char name[20] = VOICE_SESSION;

	if (voice.version[0] == 0) {
		if (apr_call(APR_SVC_MVM, 0, CVD_GET_VERSION, NULL, 0) && apr.last_opcode == 0x00011379u) {
			memcpy(voice.version, apr.last_words, sizeof(voice.version));
			voice.version[31] = 0;
		}
	}
	(void)snprintf(voice_said, sizeof(voice_said), "version \"%s\" (path service %u)", voice.version, apr.cvp_version);
	if (voice.mvm == 0) {
		(void)voice_do("manager", APR_SVC_MVM, 0, MVM_CREATE_PASSIVE, name, sizeof(name), &voice.mvm);
	}
	if (voice.mvm != 0 && voice.cvs == 0) {
		(void)voice_do("stream", APR_SVC_CVS, 0, CVS_CREATE_PASSIVE, name, sizeof(name), &voice.cvs);
	}
	return voice.mvm != 0 && voice.cvs != 0;
}

/* A parameter of the path. With the short header (V2) as our ports take it; the long one where the DSP wants that. */
static bool
voice_param(const char *what, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t body[APR_PAYLOAD_MAX];
	uint32_t head[8] = { 0, 0, 0, 12u + size, module, param, size, 0 };

	if (32u + size > sizeof(body)) {
		return false;
	}
	memcpy(body, head, 28);
	memcpy(body + 28, data, size);
	if (apr_call(APR_SVC_CVP, voice.cvp, VOICE_SET_PARAM_V2, body, (uint16_t)(28u + size)) && apr.last_opcode == APR_BASIC_RESULT &&
	    apr.last_words[1] == 0) {
		voice_note(what, true);
		return true;
	}
	head[3] = 16u + size;
	head[5] = 0;                            /* instance 0 */
	head[6] = param;
	head[7] = size;
	memcpy(body, head, 32);
	memcpy(body + 32, data, size);
	return voice_do(what, APR_SVC_CVP, voice.cvp, VOICE_SET_PARAM_V3, body, (uint16_t)(32u + size), NULL);
}

/*
 * The microphone's processing in a call as the phone's maker has it (echo canceller, noise suppression, levels): fw/voice-tx.hvt,
 * made from the phone's own acdb files by the device tree's ios27/voicetuning.py, which has the format. Without the file
 * there is only what the DSP knows by itself.
 */
#define VOICE_PAGE_SIZE         0x1000
#define VOICE_PAGE_ADDRESS      (TONE_DSP_ADDRESS + (PERIODS + 8 /* MIC_PERIODS */) * PERIOD_STRIDE)
static uint8_t *voice_page;                     /* after the microphone's buffer, in the same mapping */

static struct {
	const uint8_t *data;
	uint32_t size, topology, sets, sets_at;
	bool looked, registered;
} tuning;

static bool
tuning_word(uint32_t *at, uint32_t *word)
{
	if (tuning.size < 4 || *at > tuning.size - 4) {
		return false;
	}
	memcpy(word, tuning.data + *at, 4);
	*at += 4;
	return true;
}

static bool
tuning_there(void)
{
	extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
	uint64_t whole = 0;
	uint32_t at = 4, record = 0;

	if (tuning.looked) {
		return tuning.topology != 0;
	}
	tuning.looked = true;
	tuning.data = hakios_image_file("fw", "voice-tx.hvt", &whole, NULL);
	if (tuning.data == NULL || whole < 16 || whole > 1u << 20 || memcmp(tuning.data, "HVT1", 4) != 0) {
		return false;
	}
	tuning.size = (uint32_t)whole;
	if (!tuning_word(&at, &tuning.topology) || !tuning_word(&at, &record) || record > VOICE_PAGE_SIZE || (record & 3) != 0 ||
	    record > tuning.size - at) {
		tuning.topology = 0;
		return false;
	}
	tuning.sets_at = at + record;
	if (!tuning_word(&tuning.sets_at, &tuning.sets)) {
		tuning.topology = 0;
	}
	return tuning.topology != 0;
}

/* The topology made known to the DSP, once: its audio services keep it. */
static bool
tuning_register(void)
{
	struct { uint16_t pool, regions; uint32_t property, low, high, size; } __attribute__((packed)) map = { 3 /* pages of 4 KiB */, 1, 0,
	    (uint32_t)VOICE_PAGE_ADDRESS, (uint32_t)(VOICE_PAGE_ADDRESS >> 32), VOICE_PAGE_SIZE };
	uint32_t topologies[4] = { map.low, map.high, 0, 0 };
	const uint32_t size = tuning.sets_at - 4 - 12;

	if (tuning.registered) {
		return true;
	}
	if (voice_page == NULL) {
		return false;
	}
	memcpy(voice_page, tuning.data + 12, size);
	__asm__ volatile ("dsb sy" ::: "memory");
	if (!apr_call(APR_SVC_CORE, 0, AVCS_MAP, &map, sizeof(map)) || apr.last_opcode != 0x00012925u || apr.last_words[0] == 0) {
		voice_note("tuning's page", false);
		return false;
	}
	topologies[2] = apr.last_words[0];
	topologies[3] = size;
	tuning.registered = voice_do("topology made known", APR_SVC_CORE, 0, AVCS_REGISTER_TOPOLOGIES, topologies, sizeof(topologies), NULL);
	return tuning.registered;
}

/* The settings for this speaker and rate, given to the path one by one. */
static void
tuning_apply(bool speaker)
{
	uint32_t at = tuning.sets_at, taken = 0, refused = 0;
	char which[200] = "";
	size_t n;

	for (uint32_t i = 0; i < tuning.sets; i++) {
		uint32_t for_speaker, rate, count;

		if (!tuning_word(&at, &for_speaker) || !tuning_word(&at, &rate) || !tuning_word(&at, &count)) {
			break;
		}
		for (uint32_t k = 0; k < count; k++) {
			uint32_t head[8] = { 0, 0, 0, 0, 0, 0, 0, 0 }, module, instance, param, size;
			uint8_t body[APR_PAYLOAD_MAX];

			if (!tuning_word(&at, &module) || !tuning_word(&at, &instance) || !tuning_word(&at, &param) ||
			    !tuning_word(&at, &size) || size > sizeof(body) - sizeof(head) || ((size + 3) & ~3u) > tuning.size - at) {
				say("adsp: voice: the tuning file ends in the middle\n");
				return;
			}
			if (for_speaker == speaker && rate == voice_rate) {
				const uint32_t padded = (size + 3) & ~3u;

				head[3] = 16u + padded;
				head[4] = module;
				head[5] = instance;
				head[6] = param;
				head[7] = padded;
				memcpy(body, head, sizeof(head));
				memcpy(body + sizeof(head), tuning.data + at, padded);
				if (apr_call(APR_SVC_CVP, voice.cvp, VOICE_SET_PARAM_V3, body, (uint16_t)(sizeof(head) + padded)) &&
				    apr.last_opcode == APR_BASIC_RESULT && apr.last_words[1] == 0) {
					taken++;
				} else {
					refused++;
					n = strlen(which);
					(void)snprintf(which + n, sizeof(which) - n, " %#x.%#x(%u):%#x", module, param, size, apr.last_words[1]);
				}
			}
			at += (size + 3) & ~3u;
		}
	}
	n = strlen(voice_said);
	(void)snprintf(voice_said + n, sizeof(voice_said) - n, "; tuning (%s, %u Hz): %u taken, %u refused", speaker ? "loudspeaker" :
	    "earpiece", voice_rate, taken, refused);
	if (refused != 0) {
		n = strlen(voice_said);
		(void)snprintf(voice_said + n, sizeof(voice_said) - n, " (%s )", which);
	}
}

static bool
voice_path_as(uint32_t tx_topology, uint16_t rx_port, uint16_t tx_port)
{
	struct {
		uint16_t direction, tx_port;
		uint32_t tx_topology;
		uint16_t rx_port;
		uint32_t rx_topology, profile, mode;
		uint16_t echo_port;
		char name[20];
	} __attribute__((packed)) path = { 2 /* both */, tx_port, tx_topology, rx_port, TOPOLOGY_RX_DEFAULT,
	    0x0001135E /* no network's calibration */, 0x00010F7C /* echo reference: from inside */, 0xffff, { 0 } };
	struct { uint32_t channels, bits; uint8_t map[32]; } channels = { 2, 16, { 1, 2 } }, mic_channels = { MIC_CHANNELS, 16, { CHANNEL_MONO } };
	struct { uint32_t port; uint16_t channels, bits; uint32_t rate; uint8_t map[32]; } format = { rx_port, 2, 16, 48000, { 1, 2 } };
	const bool v22 = strncmp(voice.version, "2.2", 3) >= 0, v23 = strncmp(voice.version, "2.3", 3) >= 0;

	if (tx_topology != TOPOLOGY_NONE) {     /* Android's voice_load_topo_modules, for the microphone's way */
		if (tuning_there() && tx_topology == tuning.topology) {
			(void)tuning_register();
		}
		(void)voice_do("modules", APR_SVC_CORE, 0, AVCS_LOAD_TOPOLOGY, &tx_topology, sizeof(tx_topology), NULL);
	}
	if (!voice_do("path", APR_SVC_CVP, 0, v22 ? CVP_CREATE_V3 : CVP_CREATE_V2, &path, sizeof(path), &voice.cvp)) {
		return false;
	}
	if (apr.cvp_version < 2) {
		uint16_t count[2] = { MIC_CHANNELS, 1 };         /* microphones, then the way to the ear */

		if (v22) {
			(void)voice_do("channels", APR_SVC_CVP, voice.cvp, CVP_DEVICE_CHANNELS, count, sizeof(count), NULL);
		}
	} else {
		(void)voice_param("rx channels", VOICE_MODULE_GENERIC, 0x0001328F, &channels, sizeof(channels));
		(void)voice_param("tx channels", VOICE_MODULE_GENERIC, 0x0001328E, &mic_channels, sizeof(mic_channels));
		(void)voice_param("echo channels", VOICE_MODULE_GENERIC, 0x00013290, &channels, sizeof(channels));
	}
	if (v23) {
		(void)voice_param("rx format", VOICE_MODULE_GENERIC, 0x00013254, &format, sizeof(format));
		format.port = tx_port;
		format.channels = MIC_CHANNELS;
		format.map[0] = CHANNEL_MONO;
		format.map[1] = 0;
		(void)voice_param("tx format", VOICE_MODULE_GENERIC, 0x00013253, &format, sizeof(format));
		return voice_do("path committed", APR_SVC_CVP, voice.cvp, CVP_TOPOLOGY_COMMIT, NULL, 0, NULL);
	}
	return true;
}

/* The path with the microphone's processing asked for; where the DSP refuses that, without: a call with an echo, not a silent one. */
static bool
voice_path(uint16_t rx_port, uint16_t tx_port)
{
	const uint32_t wanted = voice_tx_topology != 0 ? voice_tx_topology : rpc_heap_state > 0 && tuning_there() ? tuning.topology :
	    TOPOLOGY_NONE;

	if (voice_path_as(wanted, rx_port, tx_port)) {
		if (tuning_there() && wanted == tuning.topology) {
			voice.tuned = true;
			tuning_apply(voice.at_speaker != 0);
		}
		return true;
	}
	if (wanted == TOPOLOGY_NONE) {
		return false;
	}
	if (voice.cvp != 0) {
		(void)voice_do("path closed", APR_SVC_CVP, voice.cvp, VOICE_DESTROY, NULL, 0, NULL);
		voice.cvp = 0;
	}
	(void)strlcat(voice_said, "; NOW WITHOUT THE PROCESSING", sizeof(voice_said));
	return voice_path_as(TOPOLOGY_NONE, rx_port, tx_port);
}

/* The end of a call, or of a start that failed: back as far as it went. The sessions stay, as Android keeps them. */
static void
voice_down(void)
{
	uint16_t handle = voice.cvp;

	if (voice.started) {
		(void)voice_do("stopped", APR_SVC_MVM, voice.mvm, MVM_STOP, NULL, 0, NULL);
	}
	if (voice.attached) {
		(void)voice_do("detached", APR_SVC_MVM, voice.mvm, MVM_DETACH_PATH, &handle, sizeof(handle), NULL);
	}
	if (voice.cvp != 0) {
		(void)voice_do("path closed", APR_SVC_CVP, voice.cvp, VOICE_DESTROY, NULL, 0, NULL);
	}
	voice.cvp = 0;
	voice.started = voice.attached = voice.running = voice.tuned = false;
	if (voice.loud_set) {
		(void)hakios_amp_volume(0x40, voice.before[0], NULL);
		(void)hakios_amp_volume(0x41, voice.before[1], NULL);
		(void)hakios_rt5514_gain(0);
		voice.loud_set = false;
		gSleepDisabledFlag = voice.sleep_before;
	}
	say("adsp: voice: over: %s\n", voice_said);
}

#define VOICE_AT_EARS   3       /* at_speaker: the headphones (their volume is the jack's driver's); the microphone as for the loudspeaker: the phone is not at the mouth */

/* The amplifiers as a call wants them; also when the volume or the speaker is changed in a call. */
static void
voice_loudness(void)
{
	const int volume = voice.quiet ? -102 : MAX(MIN(voice_volume, 0), -102),
	    speaker = voice.ears ? VOICE_AT_EARS : voice_speaker < 0 ? !hakios_audio_receiver() : voice_speaker;

	if (voice.loud_set && volume == voice.at_volume && speaker == voice.at_speaker) {
		return;
	}
	/* the loudspeaker in a call is the bottom one alone, as Android's voice-speaker is: the top one adds to the echo */
	(void)hakios_amp_volume(0x40, speaker == 1 || voice.ears ? -102 : volume, voice.loud_set ? NULL : &voice.before[0]);
	(void)hakios_amp_volume(0x41, speaker && !voice.ears ? volume : -102, voice.loud_set ? NULL : &voice.before[1]);
	/* the microphone as Android has it in a call: 16.5 dB over a recording's level at the ear, 22.5 on the speakers */
	if (!hakios_rt5514_gain(speaker ? 53 : 45)) {
		say("adsp: voice: the microphone's level was not taken\n");
	}
	if (!voice.loud_set) {
		voice.sleep_before = gSleepDisabledFlag;
		gSleepDisabledFlag = 1;
	}
	if (voice.tuned && voice.running && (speaker != 0) != (voice.at_speaker != 0)) {
		tuning_apply(speaker != 0);     /* ear and loudspeaker have settings of their own */
	}
	voice.loud_set = true;
	voice.at_volume = volume;
	voice.at_speaker = speaker;
}

/* The mute button in a call: nothing more to the network (Android's voc_set_tx_mute); the microphone itself runs on. */
static void
voice_mute(void)
{
	const bool muted = voice_muted;
	uint16_t mute[3] = { 0, muted, 20 };    /* direction (0 to the network), muted, ramp in ms */

	if (voice.quiet || muted == voice.at_muted) {
		return;
	}
	voice.at_muted = muted;                 /* once, whatever the answer */
	if (!apr_call(APR_SVC_CVS, voice.cvs, VOLUME_MUTE, mute, sizeof(mute)) || apr.last_opcode != APR_BASIC_RESULT ||
	    apr.last_words[1] != 0) {
		say("adsp: voice: the DSP did NOT take \"%s\" (%#x: %#x, %#x)\n", muted ? "muted" : "unmuted", apr.last_opcode,
		    apr.last_words[0], apr.last_words[1]);
	} else {
		say("adsp: voice: %s\n", muted ? "muted" : "unmuted");
	}
}

/*
 * A trial without the modem (voice_check=5): sessions of our own, as Android's voice engine has them for a call over the internet
 * (q6voice.c, is_voip_session). The modem's are started only when both sides say so, and then nothing runs in them here.
 */
#define MVM_CREATE_FULL         0x000110FEu
#define CVS_CREATE_FULL         0x000110F7u
#define MVM_ATTACH_STREAM       0x0001123Cu

static struct { bool on; uint16_t mvm, cvs, before_mvm, before_cvs; } alone;

static uint32_t voice_trial_codec, voice_trial_answer;

/* Somebody talks at the other end: a trial's own packets, 50 (a second) behind, one for each the DSP asks for. */
static void
alone_answer(void)
{
	while (alone.on && voice_trial_answer != 0 && apr.voice_given != apr.voice_asked) {
		const uint32_t n = apr.voice_given++;

		if (apr.voice_coded >= 50) {
			const uint32_t at = (apr.voice_coded - 50) % 64;

			if (apr.voice_packet[at].length != 0) {
				(void)apr_post(APR_SVC_CVS, alone.cvs, n, 0x00011016u, apr.voice_packet[at].bytes, apr.voice_packet[at].length);
			}
		}
	}
}

static uint32_t
alone_codec(void)
{
	return (voice_trial_codec != 0 ? voice_trial_codec : voice_rate) == 16000 ? 0x00010FC7 /* AMR wide */ : 0x00010FC6 /* AMR narrow */;
}

static bool
alone_begin(void)
{
	char name[20] = "default voip";
	struct { uint16_t direction; uint32_t encoder, decoder, network; char name[20]; } __attribute__((packed)) stream =
	    { 2, alone_codec(), alone_codec(), 0x00011362, "default voip" };
	uint32_t codec[2] = { alone_codec(), alone_codec() };

	if (alone.mvm == 0 && !voice_do("own manager", APR_SVC_MVM, 0, MVM_CREATE_FULL, name, sizeof(name), &alone.mvm)) {
		return false;
	}
	if (alone.cvs == 0) {
		uint16_t handle;

		if (!voice_do("own stream", APR_SVC_CVS, 0, CVS_CREATE_FULL, &stream, sizeof(stream), &alone.cvs)) {
			return false;
		}
		handle = alone.cvs;
		(void)voice_do("stream attached", APR_SVC_MVM, alone.mvm, MVM_ATTACH_STREAM, &handle, sizeof(handle), NULL);
	}
	(void)voice_do("codec", APR_SVC_CVS, alone.cvs, 0x00011186, codec, sizeof(codec), NULL);
	alone.before_mvm = voice.mvm;
	alone.before_cvs = voice.cvs;
	voice.mvm = alone.mvm;
	voice.cvs = alone.cvs;
	alone.on = true;
	apr.voice_coded = apr.voice_asked = apr.voice_given = 0;
	return true;
}

static void
alone_settings(void)
{
	uint32_t network = 0x00011362, codec = alone_codec();
	uint16_t timing[4] = { 0, 8000, 3300, 8300 };

	(void)voice_do("network", APR_SVC_MVM, voice.mvm, 0x0001137A, &network, sizeof(network), NULL);
	(void)voice_do("network's codec", APR_SVC_MVM, voice.mvm, 0x0001137B, &codec, sizeof(codec), NULL);
	(void)voice_do("network's kind", APR_SVC_MVM, voice.mvm, 0x0001119C, &network, sizeof(network), NULL);
	(void)voice_do("timing", APR_SVC_MVM, voice.mvm, 0x000111E0, timing, sizeof(timing), NULL);
}

static void
alone_end(void)
{
	if (alone.on) {
		voice.mvm = alone.before_mvm;
		voice.cvs = alone.before_cvs;
		alone.on = false;
	}
}

/* A call's sound, in the order of Android's voc_start_voice_call. The microphone's port and codec run already. */
static bool
voice_up(uint16_t rx_port, uint16_t tx_port, bool quiet)
{
	uint8_t dual = 1;
	uint16_t unmute[2][3] = { { 0, 0, 0 }, { 1, 0, 0 } };       /* direction (0 to the network, 1 from it), muted, ramp in ms */
	uint32_t convert[18] = { 48000, 2u << 16 | 16u, 2u << 16 | 1u };
	struct { uint32_t index; uint16_t out, in, out_map[2], in_map, weight[2], reserved; } __attribute__((packed)) mixer =
	    { 0, 2, 1, { 1, 2 }, 1, { 1u << 14, 1u << 14 }, 0 };

	voice.at_muted = !quiet && voice_muted;
	unmute[0][1] = voice.at_muted;
	voice.quiet = quiet;
	voice_loudness();
	if (!voice_sessions()) {
		goto failed;
	}
	if (!alone.on) {
		(void)voice_do("dual control", APR_SVC_MVM, voice.mvm, MVM_DUAL_CONTROL, &dual, 1, NULL);
	}
	if (!voice_path(rx_port, tx_port)) {
		goto failed;
	}
	if (apr.cvp_version >= 2) {             /* one channel in, both out */
		(void)voice_param("mixer", VOICE_MODULE_MFC, 0x00010342, &mixer, sizeof(mixer));
		(void)voice_param("converter", VOICE_MODULE_MFC, 0x00010913, convert, sizeof(convert));
	}
	if (!voice_do("enabled", APR_SVC_CVP, voice.cvp, CVP_ENABLE, NULL, 0, NULL)) {
		goto failed;
	}
	voice.attached = voice_do("attached", APR_SVC_MVM, voice.mvm, MVM_ATTACH_PATH, &voice.cvp, 2, NULL);
	if (!voice.attached) {
		goto failed;
	}
	if (alone.on) {
		alone_settings();
	}
	(void)voice_do("tx unmuted", APR_SVC_CVS, voice.cvs, VOLUME_MUTE, unmute[0], 6, NULL);
	(void)voice_do("rx unmuted", APR_SVC_CVS, voice.cvs, VOLUME_MUTE, unmute[1], 6, NULL);
	voice.started = voice_do("started", APR_SVC_MVM, voice.mvm, MVM_START, NULL, 0, NULL);
	if (!voice.started) {
		goto failed;
	}
	voice.running = true;
	voice.calls++;
	say("adsp: voice: A CALL'S SOUND RUNS (%s): %s\n", quiet ? "a trial, muted" : voice.ears ? "the headphones" : voice.at_speaker == 0 ? "the earpiece" : voice.at_speaker == 1 ? "the loudspeaker" : "both speakers", voice_said);
	return true;
failed:
	voice.failures++;
	say("adsp: voice: a call's sound did NOT start: %s\n", voice_said);
	voice_down();
	return false;
}

static void
voice_check(uint32_t steps, uint16_t rx_port, uint16_t tx_port)
{
	if (voice.cvp != 0) {
		return;                         /* a call runs */
	}
	voice_said[0] = 0;
	if (steps == 1) {
		voice.version[0] = 0;
	}
	if (voice_sessions() && steps >= 3) {
		(void)voice_path(rx_port, tx_port);
		if (voice.cvp != 0) {
			(void)voice_do("path closed", APR_SVC_CVP, voice.cvp, VOICE_DESTROY, NULL, 0, NULL);
			voice.cvp = 0;
		}
	}
	say("adsp: voice: %s\n", voice_said);
}

void hakios_voice_calls(bool sound, uint32_t states);
/* The modem's word on calls, from the baseband's bridge, under its lock: only noted here. */
void
hakios_voice_calls(bool sound, uint32_t states)
{
	if (states != voice_states || sound != voice_wanted) {
		say("adsp: voice: the modem's calls: states %#x, %s\n", states, sound ? "SOUND WANTED" : "no sound wanted");
	}
	voice_states = states;
	voice_wanted = sound;
	if (!sound) {
		voice_muted = false;            /* a mute ends with its call */
	}
	adsp_ring_self();                       /* (the sound's thread may be at rest) */
}

void hakios_voice_mute(bool muted);
/* The mute button, from the same place; done by the sound's thread. */
void
hakios_voice_mute(bool muted)
{
	voice_muted = muted;
}

static int
sysctl_voice_check SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t value = voice_check_wanted;
	int error = SYSCTL_IN(req, &value, req->newptr != USER_ADDR_NULL ? sizeof(value) : 0);

	if (error == 0 && req->newptr != USER_ADDR_NULL) {
		if (value > 5) {
			return EINVAL;
		}
		voice_check_wanted = value;     /* done by the sound's thread, which alone speaks to the DSP */
		adsp_ring_self();
	}
	return error != 0 ? error : SYSCTL_OUT(req, &value, sizeof(value));
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, voice_check, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_voice_check, "I",
    "ask the DSP's voice engine: 1 its version, 2 also its sessions, 3 also a path to the ports (never enabled), 4 a muted trial of a call, 5 the same with what it sends measured (voice_sent); 0 once done");
SYSCTL_STRING(_kern_hakios, OID_AUTO, voice, CTLFLAG_RD | CTLFLAG_LOCKED, voice_said, sizeof(voice_said),
    "what the DSP's voice engine answered");
SYSCTL_UINT(_kern_hakios, OID_AUTO, voice_call, CTLFLAG_RW | CTLFLAG_LOCKED, &voice_call_on, 0,
    "1: the DSP carries a call's sound when the modem has one");
SYSCTL_INT(_kern_hakios, OID_AUTO, voice_volume, CTLFLAG_RW | CTLFLAG_LOCKED, &voice_volume, 0, "a call's loudness in dB, -102 to 0");
SYSCTL_INT(_kern_hakios, OID_AUTO, voice_speaker, CTLFLAG_RW | CTLFLAG_LOCKED, &voice_speaker, 0, "a call on: 0 the earpiece, 1 the loudspeaker, 2 both, -1 what iOS has chosen");
SYSCTL_INT(_kern_hakios, OID_AUTO, voice_ears, CTLFLAG_RW | CTLFLAG_LOCKED, &voice_ears, 0, "1: a call goes to the headphones while iOS's route is them; 0: never");
SYSCTL_UINT(_kern_hakios, OID_AUTO, voice_tx_topology, CTLFLAG_RW | CTLFLAG_LOCKED, &voice_tx_topology, 0,
    "what the next call does to the microphone: 0 as the phone's maker has it, 0x10F70 nothing, 0x10F71 the DSP's own echo canceller");
SYSCTL_UINT(_kern_hakios, OID_AUTO, audiopd, CTLFLAG_RW | CTLFLAG_LOCKED, &rpc_audiopd, 0,
    "the DSP's audio process served its files: 1 ready (boot-arg only), 2 wanted (then a SIGINFO to hakios-fastrpc)");
SYSCTL_INT(_kern_hakios, OID_AUTO, audiopd_memory, CTLFLAG_RD | CTLFLAG_LOCKED, &rpc_heap_state, 0, "its memory: 0 ours, 1 the DSP's, -1 refused");
SYSCTL_UINT(_kern_hakios, OID_AUTO, voice_rate, CTLFLAG_RW | CTLFLAG_LOCKED, &voice_rate, 0, "whose settings that processing gets: 8000 or 16000 (from the next call)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, voice_calls, CTLFLAG_RD | CTLFLAG_LOCKED, &voice.calls, 0, "calls (and trials) whose sound was started");
SYSCTL_UINT(_kern_hakios, OID_AUTO, voice_failures, CTLFLAG_RD | CTLFLAG_LOCKED, &voice.failures, 0, "... and whose sound was not");

static int16_t *tone_buffer;
static uint32_t tone_at, tone_handle, tone_sent;

/*
 * Step 9: what Darwin plays (/dev/hakios-audio, hakios.audio.c) in place of the tone. The audio server's thread
 * offers frames to the sink below, which must not wait: they go into a ring of a fifth of a second, and each period
 * the DSP hands back is filled from it (with silence when it is empty).
 */
#define RING_FRAMES     9600u
static int16_t ring[RING_FRAMES * 2];
static volatile uint32_t ring_in, ring_out;     /* frames ever put in and taken out */
static uint32_t ring_lost;
/*
 * The stream's rest. It plays all the time, silence too: 100 periods a second to refill, a core awake for each, and the
 * DSP never idle. So with no sample from Darwin for sound_rest_ms, and nobody else at the DSP's sound, it is paused with
 * its queue of silence as it is; samples (darwin_sink) or a wish for the microphone or a call make it run on, with the
 * delay it always has. Both are sent without waiting for their answers, which get lost at times (mic_down): that
 * periods come back is the proof, and without one in half a second the run is asked for again.
 */
static uint32_t sound_rest_ms = 5000;
static volatile bool sound_resting;
static struct { uint32_t rests, again; uint64_t ms; } sound_rests;

static int
sysctl_sound_rests SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char line[160];

	(void)snprintf(line, sizeof(line), "%s; %u rests, %llu ms in all, run asked for again %u times; %u periods played, %u errors, %u underflows",
	    sound_resting ? "at rest" : "runs", sound_rests.rests, sound_rests.ms, sound_rests.again, apr.written_done, apr.write_errors,
	    apr.underflows);
	return SYSCTL_OUT(req, line, strlen(line) + 1);
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_UINT(_kern_hakios, OID_AUTO, sound_rest_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &sound_rest_ms, 0,
    "the DSP's sound stream pauses after this long without samples; 0: never");
SYSCTL_PROC(_kern_hakios, OID_AUTO, sound_rests, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, sysctl_sound_rests, "A", "... and how that went");

static uint32_t
darwin_sink(const int16_t *frames, uint32_t count)
{
	uint32_t in = ring_in, room = RING_FRAMES - (in - ring_out), n = MIN(count, room);

	for (uint32_t i = 0; i < n; i++) {
		uint32_t at = (in + i) % RING_FRAMES;

		ring[2 * at] = frames[2 * i];
		ring[2 * at + 1] = frames[2 * i + 1];
	}
	__asm__ volatile ("dmb ish" ::: "memory");
	ring_in = in + n;
	ring_lost += count - n;
	__asm__ volatile ("dmb ish" ::: "memory");      /* (the thread: sound_resting first, then a look at ring_in) */
	if (sound_resting) {
		adsp_ring_self();
	}
	return n;
}

/* A period from the ring: true when it holds sound. A period whose mean is far from zero is not sound but a fault
 * upstream (a constant level is a current through the speaker's coil): ten of them in a row and silence goes out
 * instead until it is over -- the amplifier has no protection of its own here (no DSP firmware in it). */
static bool
darwin_fill(int16_t *p)
{
	static uint32_t dc_periods;
	uint32_t out = ring_out, have = ring_in - out, n = MIN(have, (uint32_t)PERIOD_FRAMES);
	int32_t sum = 0;
	bool sound = false, mono = hakios_amp_count() < 2;     /* one speaker: both channels into it */

	for (uint32_t f = 0; f < PERIOD_FRAMES; f++) {
		int16_t l = 0, r = 0;

		if (f < n) {
			uint32_t at = (out + f) % RING_FRAMES;

			l = ring[2 * at];
			r = ring[2 * at + 1];
		}
		if (mono) {             /* one speaker plays: both channels into it, nothing of the right one lost */
			int16_t m = (int16_t)(((int32_t)l + (int32_t)r) / 2);

			l = r = m;
		}
		p[2 * f] = l;
		p[2 * f + 1] = r;
		sum += l;
		sound = sound || l > 8 || l < -8 || r > 8 || r < -8;
	}
	ring_out = out + n;
	if (sum / (int32_t)PERIOD_FRAMES > 2000 || sum / (int32_t)PERIOD_FRAMES < -2000) {
		if (++dc_periods == 10) {
			say("adsp: sound: a constant level (mean %d) for 100 ms: silence goes out until it is over\n",
			    sum / (int32_t)PERIOD_FRAMES);
		}
	} else {
		if (dc_periods >= 10) {
			say("adsp: sound: the constant level is over\n");
		}
		dc_periods = 0;
	}
	if (dc_periods >= 10) {
		memset(p, 0, PERIOD_BYTES);
		return false;
	}
	return sound;
}

static bool darwin_mode, period_had_sound;
extern volatile uint32_t hakios_jack_tone;
volatile uint32_t hakios_jack_tone;
#define AFE_PORT_HEADPHONES     0xb030          /* RX_CDC_DMA_RX_0 */
static struct { bool port, path, routed; uint32_t path_id, speaker_id; } headphones;    /* headphones_up() */

/* A period of 1 kHz at -20 dBFS in both channels (or of silence), where the DSP reads it, and the write that says so. */
static bool
tone_write(uint32_t period, bool sound)
{
	static const int16_t quarter[13] = { 0, 428, 848, 1254, 1638, 1995, 2317, 2600, 2838, 3027, 3165, 3249, 3277 };
	int16_t *p = (int16_t *)((uint8_t *)tone_buffer + PERIOD_STRIDE * period);
	uint64_t address = TONE_DSP_ADDRESS + PERIOD_STRIDE * period;
	uint32_t write[8] = { (uint32_t)address, (uint32_t)(address >> 32), tone_handle, PERIOD_BYTES, period, 0, 0, 0 };

	if (darwin_mode) {
		period_had_sound = darwin_fill(p);
		if (headphones.routed) {
			period_had_sound = false;       /* the speakers' amplifiers rest: nothing goes to them */
		}
		if (hakios_jack_tone != 0 && headphones.routed) {       /* the jack's test: 1 kHz at -20 dBFS, a second left, a second right */
			uint32_t left = hakios_jack_tone--;

			for (uint32_t f = 0; f < PERIOD_FRAMES; f++) {
				uint32_t k = tone_at++ % 48, q = k % 24;
				int16_t v = k < 24 ? quarter[q <= 12 ? q : 24 - q] : (int16_t)-quarter[q <= 12 ? q : 24 - q];

				p[2 * f] = left > 100 ? v : 0;
				p[2 * f + 1] = left > 100 ? 0 : v;
			}
		}
	}
	for (uint32_t f = 0; f < PERIOD_FRAMES && !darwin_mode; f++) {
		uint32_t k = tone_at++ % 48, q = k % 24;
		int16_t v = quarter[q <= 12 ? q : 24 - q];

		p[2 * f] = p[2 * f + 1] = !sound ? 0 : k < 24 ? v : (int16_t)-v;
	}
	for (uint32_t o = 0; o < PERIOD_BYTES; o += 64) {       /* the DSP reads the memory, not this processor's cache */
		__asm__ volatile ("dc cvac, %0" : : "r" ((uint8_t *)p + o) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	tone_sent++;
	return apr_post(APR_SVC_ASM, STREAM_PORT, 0x80000000u | period, ASM_WRITE, write, sizeof(write));
}

/* With the port running: the buffer, the path, the stream, the tone; the amplifier on once the DSP takes the samples. */
/* ---- step 10: the microphones. The tertiary TDM port takes the RT5514's frames; a stream reads them; levels said ---- */

extern bool hakios_rt5514_start(void);         /* hakios.rt5514_sunfish.c */
extern void hakios_rt5514_stop(void);

#define AFE_PORT_TERT_TDM_TX    0x9021
#define AFE_GROUP_TERT_TDM_TX   0x9121
#define AFE_CLK_TER_TDM_IBIT    0x204
#define TLMM_WEST_PA            0x03500000ul    /* gpio 53..56 (pinctrl-sdmmagpie.c), function 1 = ter_mi2s */
#define MIC_PORT                0x0201          /* session 2, stream 1 */
#define MIC_PERIODS             8
_Static_assert(VOICE_PAGE_ADDRESS == TONE_DSP_ADDRESS + (PERIODS + MIC_PERIODS) * PERIOD_STRIDE, "the tuning's page is after the microphone's buffer");
#define MIC_PERIOD_FRAMES       480             /* 10 ms */
#define MIC_PERIOD_BYTES        (MIC_PERIOD_FRAMES * 2 * MIC_CHANNELS)
#define MIC_IOVA                (TONE_IOVA + PERIODS * PERIOD_STRIDE)   /* right after the speaker's: one SMMU mapping holds both */
#define MIC_DSP_ADDRESS         (MIC_IOVA | 1ull << 32)

static int16_t *mic_buffer;
static uint32_t mic_handle;

static bool
afe_svc_param(const char *what, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t body[96];
	uint32_t head[7] = { 12u + size, 0, 0, 0, module, param, size };

	if (size > sizeof(body) - sizeof(head)) {
		return false;
	}
	memcpy(body, head, sizeof(head));
	memcpy(body + sizeof(head), data, size);
	return afe_do(what, 0, AFE_SVC_SET_PARAM, body, (uint16_t)(sizeof(head) + size));
}

static bool
afe_port_param(const char *what, uint16_t port, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t body[96];
	struct { uint16_t port, size; uint32_t zero[3]; uint32_t module, param; uint16_t param_size, reserved; } __attribute__((packed))
	head = { port, (uint16_t)(12u + size), { 0, 0, 0 }, module, param, size, 0 };

	if (size > sizeof(body) - sizeof(head)) {
		return false;
	}
	memcpy(body, &head, sizeof(head));
	memcpy(body + sizeof(head), data, size);
	return afe_do(what, port, AFE_PORT_SET_PARAM_V2, body, (uint16_t)(sizeof(head) + size));
}

static bool
mic_read(uint32_t period)
{
	uint64_t address = MIC_DSP_ADDRESS + PERIOD_STRIDE * period;
	uint32_t read[5] = { (uint32_t)address, (uint32_t)(address >> 32), mic_handle, MIC_PERIOD_BYTES, period };
	uint8_t *frames = (uint8_t *)mic_buffer + PERIOD_STRIDE * period;

	for (uint32_t o = 0; o < MIC_PERIOD_BYTES; o += 64) {   /* nothing of ours left in the cache to be written over the DSP's */
		__asm__ volatile ("dc civac, %0" : : "r" (frames + o) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	return apr_post(APR_SVC_ASM, MIC_PORT, 0x40000000u | period, 0x00010DACu, read, sizeof(read));
}

/*
 * /dev/hakios-mic, as drivers/audio/hakios.mic.c (the redwood's) makes it for the audio plug-in's input "Codec"
 * (userland/src/audio_plugin.c): 16-bit samples, one channel, 48 kHz; open while Darwin records, reads never wait and
 * keep the reader about 40 ms behind; the path up while it is open (the sound loop below brings it up and down).
 */
#define MRING_FRAMES            16384
#define MRING_KEEP              1920
#define MRING_MOST              4800

static int16_t mring[MRING_FRAMES];
static volatile uint64_t mring_written;
static uint64_t mring_read, mring_skipped, mring_dry;
static bool mring_primed;
static volatile uint32_t mic_wanted;           /* the device is open */

static void
mring_put(const int16_t *samples, uint32_t count, uint32_t stride)
{
	uint64_t at = mring_written;

	for (uint32_t i = 0; i < count; i++) {
		mring[(at + i) % MRING_FRAMES] = samples[i * stride];
	}
	__atomic_store_n(&mring_written, at + count, __ATOMIC_RELEASE);
}

static int
mic_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint64_t written = __atomic_load_n(&mring_written, __ATOMIC_ACQUIRE), avail, want;
	int error = 0;

	if (uio_resid(uio) < 2) {
		return 0;
	}
	want = (uint64_t)uio_resid(uio) / 2;
	avail = written - mring_read;
	if (avail > MRING_MOST) {
		mring_skipped += avail - MRING_KEEP;
		mring_read = written - MRING_KEEP;
		avail = MRING_KEEP;
	}
	if (!mring_primed) {
		if (avail < MRING_KEEP) {
			return 0;
		}
		mring_primed = true;
	}
	if (avail < want) {
		mring_dry++;
		mring_primed = false;
	}
	while (want > 0 && avail > 0 && error == 0) {
		uint64_t at = mring_read % MRING_FRAMES, n = MIN(want, avail);

		n = MIN(n, MRING_FRAMES - at);
		error = uiomove((caddr_t)&mring[at], (int)(n * 2), uio);
		mring_read += n;
		want -= n;
		avail -= n;
	}
	return error;
}

static int
mic_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	int error = reader_open("hakios-mic");

	if (error != 0) {
		return error;
	}
	mring_read = __atomic_load_n(&mring_written, __ATOMIC_ACQUIRE);
	mring_primed = false;
	mic_wanted = 1;
	adsp_ring_self();
	return 0;
}

static int
mic_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	mic_wanted = 0;
	reader_close();
	return 0;
}

static const struct cdevsw mic_cdevsw = {
	.d_open = mic_dev_open, .d_close = mic_dev_close, .d_read = mic_dev_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static bool mic_node_made;

static void
mic_make_node(void)
{
	int major;

	if (mic_node_made) {
		return;
	}
	major = cdevsw_add(-1, &mic_cdevsw);
	mic_node_made = major >= 0 && devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-mic") != NULL;
	say("adsp: mic: /dev/hakios-mic %s\n", mic_node_made ? "made: the microphone is Darwin's while it records" : "CANNOT BE MADE");
}

/* the path: what step 10 found to work (logs/201100-run.log) */
static struct {
	bool voted, grouped, clocked, started, codec, mapped, path_open, stream_open, running, failed;
	uint32_t vote_handle, path_id, periods, errors_said;
	uint32_t pins_before[4];
	vm_offset_t west[4], memory;
	/* levels, for step 10 */
	uint64_t sum[MIC_CHANNELS];
	int32_t peak[MIC_CHANNELS];
	uint32_t count;
} mic;

static void mic_down(void);

static bool
mic_up(void)
{
	struct { uint32_t version; uint16_t group, reserved, ports[8]; uint32_t channels, rate, bits; uint16_t slots, slot_width;
		 uint32_t slot_mask; } __attribute__((packed)) group = { 1, AFE_GROUP_TERT_TDM_TX, 0, { AFE_PORT_TERT_TDM_TX },
		 8, 48000, 32, 8, 32, 0xff };
	uint16_t enable[2] = { AFE_GROUP_TERT_TDM_TX, 1 };
	uint32_t clock_on[5] = { 1, AFE_CLK_TER_TDM_IBIT, 12288000, 1 /* attribute 1, root 0 */, 1 };
	struct { uint32_t version, channels, rate, bits; uint16_t format, sync_mode, sync_src, slots, data_out, invert, delay, slot_width;
		 uint32_t slot_mask; } __attribute__((packed)) tdm = { 1, MIC_CHANNELS, 48000, 16, 0, 0, 1, 8, 0, 0, 1, 32, 0x1 };
	struct { uint32_t version; uint16_t channels, bits; uint32_t align; uint16_t offset[8]; } __attribute__((packed)) slots =
	    { 1, MIC_CHANNELS, 16, 0, { 0, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff } };
	struct { uint16_t pool, regions; uint32_t property, low, high, size; } __attribute__((packed)) map =
	    { 3, 1, 0, (uint32_t)MIC_DSP_ADDRESS, (uint32_t)(MIC_DSP_ADDRESS >> 32), MIC_PERIODS * PERIOD_STRIDE };
	struct { uint16_t flags, mode, endpoint1, endpoint2; uint32_t topology; uint16_t channels, bits; uint32_t rate; uint8_t channel_map[8]; }
	__attribute__((packed)) path = { 0, 2 /* capture */, AFE_PORT_TERT_TDM_TX, 0xffff, 0x00010312, MIC_CHANNELS, 16, 48000, { CHANNEL_MONO } };
	struct { uint32_t flags, endpoint, topology, format; uint16_t bits, reserved; } __attribute__((packed)) open =
	    { 0, 0 /* the device matrix */, 0x00010C68, 0x00010DA5, 16, 0 };
	struct { uint32_t matrix, sessions; uint16_t session, paths, path[2]; } __attribute__((packed)) route = { 1, 1, 2, 1, { 0, 0 } };
	struct { uint32_t param, size, frames_per_buffer, block_size; uint16_t channels, bits; uint32_t rate; uint16_t is_signed, reserved;
		 uint8_t channel_map[8]; } __attribute__((packed)) encoder = { 0x00010DA3, 28, 0, 20, MIC_CHANNELS, 16, 48000, 1, 0, { CHANNEL_MONO } };
	uint32_t run[3] = { 0, 0, 0 };
	struct { uint32_t block; char name[8]; } vote = { 2, "hakmic" };
	uint16_t start[2] = { AFE_PORT_TERT_TDM_TX, 0 };
	bool posted = true;

	memset(&mic, 0, sizeof(mic));
	if (apr_call(APR_SVC_AFE, 0, AFE_HW_VOTE, &vote, sizeof(vote)) && apr.last_opcode == 0x000100F5u) {
		mic.voted = true;
		mic.vote_handle = apr.last_words[0];
	}
	/* the TDM pins to the port (function 1, 8 mA, no pull, as Android's ter_tdm_active) */
	for (unsigned i = 0; i < 4; i++) {
		/* (mapped once: `mic' is wiped every start, and a map per start ran the 8 MB I/O map space out -- a panic) */
		static vm_offset_t west_pins[4];

		if (west_pins[i] == 0) {
			west_pins[i] = ml_io_map(TLMM_WEST_PA + 0x1000ul * (53 + i), 0x1000);
		}
		mic.west[i] = west_pins[i];
		if (mic.west[i] != 0) {
			mic.pins_before[i] = *(volatile uint32_t *)mic.west[i];
			*(volatile uint32_t *)mic.west[i] = 1u << 2 | 3u << 6;
		}
	}
	mic.grouped = afe_svc_param("the TDM group: 8 slots of 32 bits at 48 kHz", 0x00010254, 0x0001029E, &group, sizeof(group)) &&
	    afe_svc_param("the TDM group enabled", 0x00010254, 0x00010256, enable, sizeof(enable));
	mic.clocked = mic.grouped && afe_svc_param("the TDM bit clock, 12.288 MHz, on", 0x0001028F, 0x00010290, clock_on, sizeof(clock_on));
	if (mic.clocked && afe_port_param("the port's TDM format: 1 channel, 16 bits, slot 0", AFE_PORT_TERT_TDM_TX, 0x0001020C,
	    0x0001029D, &tdm, sizeof(tdm)) && afe_port_param("the port's slot mapping", AFE_PORT_TERT_TDM_TX, 0x0001028A, 0x00010297,
	    &slots, sizeof(slots))) {
		mic.started = afe_do("the port started", AFE_PORT_TERT_TDM_TX, AFE_PORT_START, start, sizeof(start));
	}
	mic.codec = mic.started && hakios_rt5514_start();
	if (mic.codec && mic_buffer == NULL) {
		vm_offset_t memory = 0;

		if (kmem_alloc_contig(kernel_map, &memory, MIC_PERIODS * PERIOD_STRIDE, PAGE_MASK, 0, 0, KMA_DATA | KMA_ZERO,
		    VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS && hakios_sm7150_smmu_pages(TONE_SID, MIC_IOVA, kvtophys(memory),
		    MIC_PERIODS * PERIOD_STRIDE >> 12)) {
			mic_buffer = (int16_t *)memory;         /* kept for the rest of the run, and the SMMU's mapping with it */
		}
	}
	if (mic.codec && mic_buffer != NULL && apr_call(APR_SVC_ASM, 0, ASM_MAP, &map, sizeof(map)) && apr.last_opcode == 0x00010D93u &&
	    apr.last_words[0] != 0) {
		mic.mapped = true;
		mic_handle = apr.last_words[0];
	}
	/* (the DSP leaves this one unanswered now and then, logs/204554-run.log, while it answers everything else: asked again) */
	for (unsigned tries = 0; mic.mapped && !mic.path_open && tries < 3; tries++) {
		if (apr_call(APR_SVC_ADM, AFE_PORT_TERT_TDM_TX, ADM_OPEN, &path, sizeof(path)) && apr.last_opcode == 0x00010329u &&
		    apr.last_words[0] == 0) {
			mic.path_open = true;
			mic.path_id = apr.last_words[1] & 0xffff;
		} else {
			say("adsp: mic: the capture path not opened (try %u: answer %#x, status %#x)\n", tries + 1, apr.last_opcode,
			    apr.last_words[0]);
		}
	}
	if (mic.path_open) {
		route.path[0] = (uint16_t)mic.path_id;
		mic.stream_open = basic_ok("the stream opened for reading", APR_SVC_ASM, MIC_PORT, 0x00010DB4u, &open, sizeof(open));
	}
	if (mic.stream_open && basic_ok("the stream routed from the path", APR_SVC_ADM, 0, ADM_ROUTE, &route, sizeof(route)) &&
	    basic_ok("the encoder: 48 kHz, 16 bits, 1 channel", APR_SVC_ASM, MIC_PORT, 0x00010C10u, &encoder, sizeof(encoder))) {
		mic.running = basic_ok("the stream run", APR_SVC_ASM, MIC_PORT, ASM_RUN, run, sizeof(run));
	}
	apr.read_done = apr.read_errors = 0;
	for (uint32_t p = 0; p < MIC_PERIODS && mic.running && posted; p++) {
		posted = mic_read(p);
	}
	if (!mic.running || !posted) {
		say("adsp: mic: the path did not come up: given back\n");
		mic_down();
		mic.failed = true;
		return false;
	}
	say("adsp: mic: THE MICROPHONE LISTENS (capture path %u)\n", mic.path_id);
	return true;
}

/* the buffers the DSP filled: into the ring (slot 0) and the levels; each handed back. False when one cannot be. */
static bool
mic_poll(void)
{
	for (uint32_t p = 0; p < MIC_PERIODS; p++) {
		int16_t *frames;
		uint32_t n;

		if (!(apr.read_done & (1u << p))) {
			continue;
		}
		frames = (int16_t *)((uint8_t *)mic_buffer + PERIOD_STRIDE * p);
		n = MIN(apr.read_bytes[p], (uint32_t)MIC_PERIOD_BYTES) / 2;
		apr.read_done &= ~(1u << p);
		for (uint32_t o = 0; o < MIC_PERIOD_BYTES; o += 64) {
			__asm__ volatile ("dc ivac, %0" : : "r" ((uint8_t *)frames + o) : "memory");
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		mring_put(frames, n / MIC_CHANNELS, MIC_CHANNELS);
		for (uint32_t f = 0; f < n; f++) {
			int32_t v = frames[f];
			unsigned c = f % MIC_CHANNELS;

			mic.sum[c] += (uint64_t)((int64_t)v * v);
			mic.peak[c] = MAX(mic.peak[c], v < 0 ? -v : v);
		}
		mic.count += n / MIC_CHANNELS;
		mic.periods++;
		if (!mic_read(p)) {
			return false;
		}
	}
	if (apr.read_errors != mic.errors_said && apr.read_errors % 100 == 1) {
		mic.errors_said = apr.read_errors;
		say("adsp: mic: %u capture buffers came back with an error\n", apr.read_errors);
	}
	return true;
}

/* back, in the opposite order, as far as it was done */
static void
mic_down(void)
{
	uint16_t disable[2] = { AFE_GROUP_TERT_TDM_TX, 0 }, start[2] = { AFE_PORT_TERT_TDM_TX, 0 };
	uint32_t clock_off[5] = { 1, AFE_CLK_TER_TDM_IBIT, 12288000, 1, 0 };

	/*
	 * No ASM_PAUSE first: closing the stream stops it. The pause's answer was missed half the time (it came under
	 * another token while a playback stream paused too), so mic_down waited 3 s -- and a recording's stop in
	 * mediaserverd timed out on the audio node and broke (-[BWGraph stop:] graph stop timeout, brk).
	 */
	if (mic.stream_open) {
		(void)basic_ok("the stream closed", APR_SVC_ASM, MIC_PORT, ASM_CLOSE, NULL, 0);
	}
	if (mic.path_open) {
		(void)basic_ok("the capture path closed", APR_SVC_ADM, (uint16_t)mic.path_id, ADM_CLOSE, NULL, 0);
	}
	if (mic.mapped) {
		(void)basic_ok("the buffer taken back", APR_SVC_ASM, 0, ASM_UNMAP, &mic_handle, sizeof(mic_handle));
	}
	if (mic.codec) {
		hakios_rt5514_stop();
	}
	if (mic.started) {
		(void)afe_do("the port stopped", AFE_PORT_TERT_TDM_TX, AFE_PORT_STOP, start, sizeof(start));
	}
	if (mic.clocked) {
		(void)afe_svc_param("the TDM bit clock off", 0x0001028F, 0x00010290, clock_off, sizeof(clock_off));
	}
	if (mic.grouped) {
		(void)afe_svc_param("the TDM group disabled", 0x00010254, 0x00010256, disable, sizeof(disable));
	}
	for (unsigned i = 0; i < 4; i++) {
		if (mic.west[i] != 0) {
			*(volatile uint32_t *)mic.west[i] = mic.pins_before[i];
		}
	}
	if (mic.voted) {
		uint32_t devote[2] = { 2, mic.vote_handle };

		(void)afe_do("the vote for LPASS's core given back", 0, AFE_HW_DEVOTE, devote, sizeof(devote));
	}
	if (mic.running) {
		uint64_t mean = mic.count != 0 ? mic.sum[0] / mic.count : 0;
		uint32_t rms = 0;

		while (rms < 32768 && (uint64_t)(rms + 1) * (rms + 1) <= mean) {
			rms++;
		}
		say("adsp: mic: the microphone stopped after %u periods (%u with an error): rms %u, peak %d of 32768\n", mic.periods,
		    apr.read_errors, rms, mic.peak[0]);
	}
	mic.voted = mic.grouped = mic.clocked = mic.started = mic.codec = mic.mapped = mic.path_open = mic.stream_open = false;
	mic.running = false;
}

/*
 * What a call would send, measured without one: in a muted trial (voice_check=5) the microphone's stream is moved over to the DSP's
 * recording of the way to the network (Android's incall recording: voc_start_record and the pseudo port 0x8004), so an echo canceller
 * that lets nothing through is seen here and not by the person called. Only levels are kept, and never in a call.
 */
#define AFE_PORT_VOICE_SENT     0x8004
#define IRECORD_START           0x000112BEu
#define IRECORD_STOP            0x00011237u

static bool tap_wanted;
static struct { bool tried, port, path, recording, moved; uint32_t path_id; } tap;
static char tap_said[320];

static void
tap_level(const char *of)
{
	const uint64_t mean = mic.count != 0 ? mic.sum[0] / mic.count : 0;
	const size_t n = strlen(tap_said);
	uint32_t rms = 0;

	while (rms < 32768 && (uint64_t)(rms + 1) * (rms + 1) <= mean) {
		rms++;
	}
	(void)snprintf(tap_said + n, sizeof(tap_said) - n, "%s%s: rms %u, peak %d over %u ms", n != 0 ? "; " : "", of, rms, mic.peak[0], mic.count / 48);
	mic.sum[0] = 0;
	mic.peak[0] = 0;
	mic.count = 0;
}

static bool
tap_route(uint32_t path)
{
	struct { uint32_t matrix, sessions; uint16_t session, paths, path[2]; } __attribute__((packed)) route = { 1, 1, 2, 1, { (uint16_t)path, 0 } };

	return basic_ok("the microphone's stream moved to another path", APR_SVC_ADM, 0, ADM_ROUTE, &route, sizeof(route));
}

static void
tap_up(void)
{
	struct { uint32_t version; uint16_t bits, channels, format, real_time; uint32_t rate; } __attribute__((packed)) port = { 1, 16, 1, 0, 1, 48000 };
	struct { uint16_t flags, mode, endpoint1, endpoint2; uint32_t topology; uint16_t channels, bits; uint32_t rate; uint8_t channel_map[8]; }
	__attribute__((packed)) path = { 0, 2 /* capture */, AFE_PORT_VOICE_SENT, 0xffff, 0x00010312, 1, 16, 48000, { CHANNEL_MONO } };
	struct { uint32_t from_network, to_network; uint16_t port; uint32_t mode; } __attribute__((packed)) record =
	    { 0x00010F78 /* not */, 0x00010F79 /* at the stream's end */, 0xffff /* the pseudo ports */, 0x00010F7B };
	uint16_t start[2] = { AFE_PORT_VOICE_SENT, 0 };

	tap.tried = true;
	tap.port = afe_port_param("the recording's port", AFE_PORT_VOICE_SENT, 0x0001020C, 0x00010219, &port, sizeof(port)) &&
	    afe_do("the recording's port started", AFE_PORT_VOICE_SENT, AFE_PORT_START, start, sizeof(start));
	if (tap.port && apr_call(APR_SVC_ADM, AFE_PORT_VOICE_SENT, ADM_OPEN, &path, sizeof(path)) && apr.last_opcode == 0x00010329u &&
	    apr.last_words[0] == 0) {
		tap.path = true;
		tap.path_id = apr.last_words[1] & 0xffff;
	}
	tap.recording = tap.path && basic_ok("the recording started", APR_SVC_CVS, voice.cvs, IRECORD_START, &record, sizeof(record));
	tap.moved = tap.recording && tap_route(tap.path_id);
	if (!tap.moved) {
		(void)strlcat(tap_said, "; the way out CANNOT BE MEASURED", sizeof(tap_said));
	}
	mic.sum[0] = 0;
	mic.peak[0] = 0;
	mic.count = 0;
}

static void
tap_down(void)
{
	uint16_t start[2] = { AFE_PORT_VOICE_SENT, 0 };

	if (tap.moved) {
		tap_level("sent");
		(void)tap_route(mic.path_id);
	}
	if (tap.recording) {
		(void)basic_ok("the recording stopped", APR_SVC_CVS, voice.cvs, IRECORD_STOP, NULL, 0);
	}
	if (tap.path) {
		(void)basic_ok("the recording's path closed", APR_SVC_ADM, (uint16_t)tap.path_id, ADM_CLOSE, NULL, 0);
	}
	if (tap.port) {
		(void)afe_do("the recording's port stopped", AFE_PORT_VOICE_SENT, AFE_PORT_STOP, start, sizeof(start));
	}
	if (tap.tried) {
		const size_t n = strlen(tap_said);

		(void)snprintf(tap_said + n, sizeof(tap_said) - n, "; %u packets coded, %u asked for, %u handled", apr.voice_coded, apr.voice_asked, apr.voice_given);
		say("adsp: voice: %s\n", tap_said);
	}
	memset(&tap, 0, sizeof(tap));
	tap_wanted = false;
}
SYSCTL_UINT(_kern_hakios, OID_AUTO, voice_trial_codec, CTLFLAG_RW | CTLFLAG_LOCKED, &voice_trial_codec, 0, "voice_check=5: the call's codec for 8000 or 16000 Hz; 0 as voice_rate");
SYSCTL_UINT(_kern_hakios, OID_AUTO, voice_trial_answer, CTLFLAG_RW | CTLFLAG_LOCKED, &voice_trial_answer, 0, "voice_check=5: 1 the other end says what we said a second ago");
SYSCTL_STRING(_kern_hakios, OID_AUTO, voice_sent, CTLFLAG_RD | CTLFLAG_LOCKED, tap_said, sizeof(tap_said),
    "the last trial with voice_check=5: how loud the microphone was and what a call would have sent");

/* step 10: the path for `seconds', its levels said every second (no Darwin) */
static void
step_mic(uint32_t seconds)
{
	uint32_t waited = 0;

	say("adsp: step 10: THE MICROPHONES for %u s: the tertiary TDM port (AFE %#x), the RT5514, a capture stream\n",
	    seconds, AFE_PORT_TERT_TDM_TX);
	if (!mic_up()) {
		return;
	}
	while (waited < seconds * 1000 && mic_poll()) {
		sleep_ms(1);
		waited++;
		glink_poll();
		if (waited % 1000 == 0) {
			uint32_t rms[MIC_CHANNELS] = { 0 };

			for (unsigned c = 0; c < MIC_CHANNELS; c++) {
				uint64_t mean = mic.count != 0 ? mic.sum[c] / mic.count : 0;

				while ((uint64_t)(rms[c] + 1) * (rms[c] + 1) <= mean) {
					rms[c]++;
				}
				mic.sum[c] = 0;
			}
			say("adsp: mic: %u s: %u periods (%u errors): rms %u peak %d\n", waited / 1000, mic.periods, apr.read_errors, rms[0],
			    mic.peak[0]);
			mic.count = 0;
			mic.peak[0] = 0;
		}
	}
	mic_down();
}

/*
 * The amplifiers made ready on a thread of their own, the DSP answered meanwhile. Their firmware goes over I2C for some
 * 10 s, and the DSP's sensors process waited all that time for the answer to its first message (12-22).
 */
static struct {
	int volume;
	bool stereo, ready;
	volatile bool over;
} amps;

static void
amps_ready_up(void)
{
	amps.ready = hakios_amp_prepare(0x41, amps.volume);
	if (amps.stereo && hakios_amp_prepare(0x40, amps.volume)) {
		amps.ready = true;
		say("adsp: sound: STEREO: the earpiece's amplifier (0x40) is the left speaker, the bottom one (0x41) the right\n");
	}
	/*
	 * The first power-up is slow (the firmware's core is started then, with a reset and the DSP clock cycled: some
	 * 100 ms each), and done in the middle of a sound it cost frames (6304 lost at the first sound, logs/154212-run.log):
	 * done once here, with the port's clock running and nothing playing, then paused; a sound later only resumes.
	 */
	if (amps.ready && hakios_amp_start() && hakios_amp_pause()) {
		say("adsp: sound: the amplifiers warmed up and paused before anything plays\n");
	}
	amps.ready = hakios_amp_count() != 0;
}

static void
amps_thread(__unused void *parameter, __unused wait_result_t result)
{
	amps_ready_up();
	__asm__ volatile ("dmb ish" ::: "memory");
	amps.over = true;
	adsp_ring_self();
	thread_terminate(current_thread());
}

static bool
amps_ready(int volume, bool stereo)
{
	thread_t thread;

	amps.volume = volume;
	amps.stereo = stereo;
	amps.over = false;
	if (kernel_thread_start(amps_thread, NULL, &thread) != KERN_SUCCESS) {
		amps_ready_up();
		return amps.ready;
	}
	thread_deallocate(thread);
	while (!amps.over) {
		adsp_ring_wait(10);
		glink_poll();
		qrtr_step();
	}
	__asm__ volatile ("dmb ish" ::: "memory");
	return amps.ready;
}

static void macros_poll(void);
static volatile uint32_t macros_wanted, macros_asked, macros_done;
extern void hakios_jack_start(void);            /* sm7150_jack.c */

static void
step_tone(bool darwin)
{
	struct { uint16_t pool, regions; uint32_t property, low, high, size; } __attribute__((packed)) map =
	    { 3 /* pages of 4 KiB */, 1, 0, (uint32_t)TONE_DSP_ADDRESS, (uint32_t)(TONE_DSP_ADDRESS >> 32), PERIODS * PERIOD_STRIDE };
	struct { uint16_t flags, mode, endpoint1, endpoint2; uint32_t topology; uint16_t channels, bits; uint32_t rate; uint8_t channel_map[8]; }
	__attribute__((packed)) path = { 0, 1 /* playback */, AFE_PORT_SEC_MI2S_RX, 0xffff, 0x00010312 /* no processing */, 2, 16, 48000, { 1, 2 } };
	struct { uint32_t flags; uint16_t sink, bits; uint32_t topology, format; } __attribute__((packed)) open =
	    { 0, 0, 16, 0x00010C68 /* no processing */, 0x00010DA5 /* linear PCM, channels mapped */ };
	struct { uint32_t matrix, sessions; uint16_t session, paths, path[2]; } __attribute__((packed)) route = { 0, 1, 1, 1, { 0, 0 } };
	struct { uint32_t size; uint16_t channels, bits; uint32_t rate; uint16_t is_signed, reserved; uint8_t channel_map[8]; }
	__attribute__((packed)) format = { 20, 2, 16, 48000, 1, 0, { 1, 2 } };
	uint32_t run[3] = { 0, 0, 0 }, seconds = 2, tone_periods, played = 0, path_id = 0;
	int volume = -30;
	uint32_t below = 30;
	bool mapped = false, path_open = false, stream_open = false, running = false, amp_ready = false, amp_on = false;
	vm_offset_t memory = 0;

	PE_parse_boot_argn("adsp_tone", &seconds, sizeof(seconds));
	PE_parse_boot_argn("adsp_below", &below, sizeof(below));        /* decibels under the amplifier's full digital volume: 20 at least */
	seconds = MIN(MAX(seconds, 1u), 3u);
	volume = -(int)MIN(MAX(below, 20u), 102u);
	tone_periods = seconds * 100;
	if (darwin) {
		below = 0;              /* Darwin's sound at the amplifier's full digital volume, as the stock system: the amplifier's driver
		                         * holds it 6 dB lower by itself when the protection firmware is not running in it */
		PE_parse_boot_argn("adsp_below", &below, sizeof(below));
		volume = -(int)MIN(below, 102u);
		say("adsp: step 9: DARWIN'S SOUND to the bottom speaker until the run ends, its amplifier at %d dB\n", volume);
	} else {
		say("adsp: step 8: A TONE: 1 kHz at -20 dBFS for %u s from the bottom speaker, its amplifier at %d dB\n", seconds, volume);
	}

	/*
	 * The speaker's buffers and the microphone's together, in one mapping: a second hakios_sm7150_smmu_pages() for the
	 * same stream makes a new page table for it and the first mapping is gone (the DSP stopped answering when the
	 * microphone's buffer was mapped while the speaker played, logs/202230-run.log).
	 */
	if (kmem_alloc_contig(kernel_map, &memory, (PERIODS + MIC_PERIODS) * PERIOD_STRIDE + VOICE_PAGE_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS || !hakios_sm7150_smmu_pages(TONE_SID, TONE_IOVA,
	    kvtophys(memory), ((PERIODS + MIC_PERIODS) * PERIOD_STRIDE + VOICE_PAGE_SIZE) >> 12)) {
		say("adsp: stream: no buffer the DSP can read (memory or the SMMU)\n");
		return;
	}
	tone_buffer = (int16_t *)memory;
	mic_buffer = (int16_t *)(memory + PERIODS * PERIOD_STRIDE);
	voice_page = (uint8_t *)(memory + (PERIODS + MIC_PERIODS) * PERIOD_STRIDE);
	say("adsp: stream: %u bytes at pa %#llx shown to the DSP as %#llx (stream %#x)\n", PERIODS * PERIOD_STRIDE, kvtophys(memory),
	    TONE_DSP_ADDRESS, TONE_SID);
	/* the amplifier configured and read back before anything plays; GLOBAL_EN only once the DSP is taking samples */
	if (darwin) {
		uint32_t stereo = 1;            /* boot-arg adsp_stereo=0: the bottom speaker alone */

		PE_parse_boot_argn("adsp_stereo", &stereo, sizeof(stereo));
		amp_ready = amps_ready(volume, stereo != 0);
	} else {
		amp_ready = hakios_amp_prepare(0x41, volume);
	}
	if (!amp_ready) {
		say("adsp: the amplifier is not ready: the stream is run without it (nothing will be heard)\n");
	}
	if (apr_call(APR_SVC_ASM, 0, ASM_MAP, &map, sizeof(map)) && apr.last_opcode == 0x00010D93u && apr.last_words[0] != 0) {
		mapped = true;
		tone_handle = apr.last_words[0];
	}
	say("adsp: stream: the buffer made known to the DSP: %s (answer %#x: %#x %#x)\n", mapped ? "a handle" : "REFUSED", apr.last_opcode,
	    apr.last_words[0], apr.last_words[1]);
	if (mapped && apr_call(APR_SVC_ADM, AFE_PORT_SEC_MI2S_RX, ADM_OPEN, &path, sizeof(path)) && apr.last_opcode == 0x00010329u &&
	    apr.last_words[0] == 0) {
		path_open = true;
		path_id = apr.last_words[1] & 0xffff;
	}
	if (mapped) {
		say("adsp: stream: the device path to the port: %s (answer %#x: status %#x, id %u)\n", path_open ? "open" : "REFUSED",
		    apr.last_opcode, apr.last_words[0], path_id);
	}
	if (path_open) {
		route.path[0] = (uint16_t)path_id;
		headphones.speaker_id = path_id;
		stream_open = basic_ok("the stream opened for writing", APR_SVC_ASM, STREAM_PORT, ASM_OPEN_WRITE, &open, sizeof(open));
	}
	if (stream_open && basic_ok("the stream routed to the path", APR_SVC_ADM, 0, ADM_ROUTE, &route, sizeof(route)) &&
	    basic_ok("the stream's format: 48 kHz, 16 bits, stereo", APR_SVC_ASM, STREAM_PORT, ASM_FORMAT, &format, sizeof(format))) {
		running = basic_ok("the stream run", APR_SVC_ASM, STREAM_PORT, ASM_RUN, run, sizeof(run));
	}
	if (running && darwin) {
		/*
		 * Until the run ends: every period the DSP hands back goes out again, filled from the ring. The amplifier is on
		 * while there is sound and for three seconds after, then paused (configured, GLOBAL_EN off); an error bit, looked
		 * for every half second while it is on, powers it down for the rest of the run.
		 */
		uint32_t silent_ms = 0, look_ms = 0, report_ms = 0, starts = 0, mic_idle_ms = 0, ears_ms = 0;
		bool wrote = true, dead = !amp_ready, ears_refused = false;

		uint32_t trial_ms = 0, quiet_ms = 0, resumed_ms = 0, resumed_done = 0;

		PE_parse_boot_argn("voice_call", &voice_call_on, sizeof(voice_call_on));
		darwin_mode = true;
		apr.done_periods = 0;
		apr.written_done = apr.write_errors = apr.underflows = 0;
		tone_sent = 0;
		for (uint32_t p = 0; p < PERIODS && wrote; p++) {
			wrote = tone_write(p, false);
		}
		hakios_audio_set_sink("the Pixel 4a's bottom speaker, through the audio DSP", darwin_sink);
		mic_make_node();
		hakios_jack_start();
		say("adsp: sound: DARWIN'S SOUND GOES TO THE SPEAKER from here on (amplifier %d dB down%s)\n", -volume,
		    dead ? "; THE AMPLIFIER IS NOT READY: nothing will be heard" : "");
		while (wrote) {
			bool sound_now = false;
			uint64_t waited_from = mach_absolute_time(), waited_ns;
			uint32_t step;

			/* (the microphone's periods are looked for every 1 ms while it runs, as before) */
			if (mic.running) {
				sleep_ms(1);
			} else {
				adsp_ring_wait(sound_resting ? 200 : 10);       /* (who wants something rings) */
			}
			absolutetime_to_nanoseconds(mach_absolute_time() - waited_from, &waited_ns);
			step = (uint32_t)MAX(1ull, MIN(waited_ns / NSEC_PER_MSEC, 1000ull));    /* the ms the counts below go by */
			glink_poll();
			qrtr_step();
			const bool stream_needed = sound_rest_ms == 0 || ring_in != ring_out || mic_wanted != 0 || mic.running ||
			    voice_wanted || voice.running || voice_check_wanted != 0 || trial_ms != 0 || headphones.routed ||
			    macros_asked != macros_done;

			if (sound_resting) {
				sound_rests.ms += step;
			}
			if (sound_resting && stream_needed) {
				if (apr_post(APR_SVC_ASM, STREAM_PORT, 0x71, ASM_RUN, run, sizeof(run))) {
					sound_resting = false;
					resumed_done = apr.written_done;
					resumed_ms = 1;
				}
			} else if (resumed_ms != 0) {
				if (apr.written_done != resumed_done) {
					resumed_ms = 0;
				} else if ((resumed_ms += step) >= 500) {
					resumed_ms = 1;
					if (sound_rests.again++ < 10) {
						say("adsp: sound: no period back half a second after the rest: run asked for again\n");
					}
					(void)apr_post(APR_SVC_ASM, STREAM_PORT, 0x71, ASM_RUN, run, sizeof(run));
				}
			}
			for (uint32_t p = 0; p < PERIODS && wrote; p++) {
				if (apr.done_periods & (1u << p)) {
					apr.done_periods &= ~(1u << p);
					wrote = tone_write(p, false);
					sound_now = sound_now || period_had_sound;
				}
			}
			const bool call = trial_ms != 0 || (voice_call_on != 0 && voice_wanted), mic_needed = mic_wanted != 0 || call;

			/* the microphone: up while Darwin has /dev/hakios-mic open or a call runs, down 3 s after */
			if (mic_needed && !mic.running && !mic.failed) {
				(void)mic_up();
				mic_idle_ms = 0;
			} else if (mic.running) {
				mic_idle_ms = mic_needed ? 0 : mic_idle_ms + step;
				if (!mic_poll() || mic_idle_ms >= 3000) {
					mic_down();
				}
			} else if (!mic_needed) {
				mic.failed = false;             /* (a failed start is tried again when Darwin opens it anew) */
			}
			/*
			 * The headphones: iOS's route says so and the plug is in. In a call the path is made anew at the other port, once the route
			 * has stood for 300 ms (iOS changes it back and forth while it settles); macros_poll() ends it before the port goes.
			 */
			const bool ears = voice_ears != 0 && headphones.routed && !ears_refused && !tap_wanted && hakios_audio_headphones();

			ears_ms = voice.running && ears != voice.ears ? ears_ms + step : 0;
			if (ears_ms >= 300 && !alone.on) {
				say("adsp: voice: the call moves to %s\n", ears ? "the headphones" : "the phone's own speakers");
				voice_down();
			}
			if (call && !voice.running && !voice.failed && (mic.running || mic.failed)) {
				voice_said[0] = 0;
				if (tap_wanted && trial_ms != 0 && !voice_wanted) {
					(void)voice_sessions();         /* (the modem's, to go back to) */
					(void)alone_begin();
				}
				voice.ears = ears;
				voice.failed = !voice_up(ears ? AFE_PORT_HEADPHONES : AFE_PORT_SEC_MI2S_RX, AFE_PORT_TERT_TDM_TX, trial_ms != 0);
				if (voice.failed && ears) {     /* rather at the phone's own ear than not heard: until this call ends */
					ears_refused = true;
					voice.failed = false;
				}
			} else if (!call) {
				if (voice.running) {
					tap_down();
					voice_down();
				}
				alone_end();
				voice.failed = ears_refused = false;
			}
			if (voice.running) {
				voice_loudness();
				voice_mute();
				alone_answer();
				if (tap_wanted && voice.quiet && mic.running && !voice_wanted) {
					if (!tap.tried && trial_ms == 9000) {
						tap_level("");  /* (from here on) */
						tap_said[0] = 0;
					} else if (!tap.tried && trial_ms != 0 && trial_ms < 6000) {
						tap_level("the microphone");
						tap_up();
					}
				}
				sound_now = sound_now || !voice.ears;   /* the amplifiers stay on: the voice does not pass through here */
			}
			if (trial_ms != 0) {
				trial_ms = trial_ms > step ? trial_ms - step : 0;
			}
			macros_poll();
			if (voice_check_wanted != 0) {
				if (voice_check_wanted >= 4) {
					trial_ms = voice_check_wanted == 4 ? 3000 : 9000;
					tap_wanted = voice_check_wanted == 5;
					tap_said[0] = 0;
				} else {
					voice_check(voice_check_wanted, AFE_PORT_SEC_MI2S_RX, AFE_PORT_TERT_TDM_TX);
				}
				voice_check_wanted = 0;
			}
			silent_ms = sound_now ? 0 : silent_ms + step;
			if (!dead && sound_now && !amp_on) {
				amp_on = hakios_amp_start();
				starts++;
				if (!amp_on) {
					dead = true;
					hakios_amp_stop();
					say("adsp: sound: the amplifier did not come on: off for the rest of the run\n");
				}
			} else if (amp_on && silent_ms >= 3000) {
				amp_on = false;
				if (!hakios_amp_pause()) {
					dead = true;
					hakios_amp_stop();
					say("adsp: sound: the amplifier did not pause: powered down for the rest of the run\n");
				}
			}
			if (amp_on && (look_ms += step) >= 500) {
				look_ms = 0;
				if (!hakios_amp_healthy()) {
					amp_on = false;
					dead = true;
					hakios_amp_stop();
					say("adsp: sound: THE AMPLIFIER REPORTS AN ERROR: powered down for the rest of the run\n");
				}
			}
			quiet_ms = stream_needed || amp_on || resumed_ms != 0 ? 0 : quiet_ms + step;
			if (!sound_resting && quiet_ms != 0 && quiet_ms >= sound_rest_ms) {
				quiet_ms = 0;
				if (apr_post(APR_SVC_ASM, STREAM_PORT, 0x70, ASM_PAUSE, NULL, 0)) {
					sound_resting = true;
					sound_rests.rests++;
					__asm__ volatile ("dmb ish" ::: "memory");
					if (ring_in != ring_out) {
						adsp_rung = 1;          /* (samples came just now: no wait) */
					}
				}
			}
			if ((report_ms += step) >= 30000) {
				report_ms = 0;
				say("adsp: sound: %u periods played (%u errors, %u underflows), %u frames lost at the ring, amplifier %s, on %u times; "
				    "GLINK interrupt %s, rang %llu times\n",
				    apr.written_done, apr.write_errors, apr.underflows, ring_lost, dead ? "dead" : amp_on ? "on" : "paused", starts,
				    adsp_ring_state > 0 ? "attached" : "NOT attached", adsp_rings);
			}
		}
		hakios_audio_set_sink("nothing", NULL);
		if (voice.running) {
			tap_down();
			voice_down();
		}
		if (mic.running) {
			mic_down();
		}
		darwin_mode = false;
		say("adsp: sound: the stream stopped taking periods: over\n");
	} else if (running) {
		uint32_t waited = 0, amp_ms = 0;
		bool wrote = true;

		apr.done_periods = 0;
		apr.written_done = apr.write_errors = apr.underflows = 0;
		tone_sent = 0;
		for (uint32_t p = 0; p < PERIODS && wrote; p++) {
			wrote = tone_write(p, true);
		}
		/* until the tone's periods are played (and at most 6 s): a period that comes back is filled and written again */
		while (wrote && played < tone_periods && waited < 6000) {
			sleep_ms(1);
			waited++;
			glink_poll();
			for (uint32_t p = 0; p < PERIODS && wrote; p++) {
				if (apr.done_periods & (1u << p)) {
					apr.done_periods &= ~(1u << p);
					played++;
					if (tone_sent < tone_periods + PERIODS) {
						wrote = tone_write(p, tone_sent < tone_periods);
					}
				}
			}
			if (amp_ready && !amp_on && apr.written_done >= 1) {     /* the DSP takes the samples: the bit clock carries them */
				amp_on = hakios_amp_start();
				say("adsp: THE AMPLIFIER IS %s with the tone playing\n", amp_on ? "ON" : "NOT on");
				amp_ready = amp_on;
			}
			if (amp_on && ++amp_ms >= 3000) {
				break;                                  /* never on for more than 3 s */
			}
		}
		say("adsp: stream: %u periods written, %u played (%u with an error), %u underflows, in %u ms\n", tone_sent, apr.written_done,
		    apr.write_errors, apr.underflows, waited);
	}
	/* back: the amplifier first, then the stream, the path, the buffer */
	hakios_amp_stop();
	if (running) {
		(void)basic_ok("the stream paused", APR_SVC_ASM, STREAM_PORT, ASM_PAUSE, NULL, 0);
	}
	if (stream_open) {
		(void)basic_ok("the stream closed", APR_SVC_ASM, STREAM_PORT, ASM_CLOSE, NULL, 0);
	}
	if (path_open) {
		(void)basic_ok("the device path closed", APR_SVC_ADM, (uint16_t)path_id, ADM_CLOSE, NULL, 0);
	}
	if (mapped) {
		(void)basic_ok("the buffer taken back from the DSP", APR_SVC_ASM, 0, ASM_UNMAP, &tone_handle, sizeof(tone_handle));
	}
}

static void
step_port(uint32_t hold_seconds, bool with_amp, bool with_tone, bool darwin)
{
	/* the port's parameter: port and size (16 bits each), no address, no handle; module, parameter, size; the I2S format */
	struct {
		uint16_t port, size;
		uint32_t zero[3];
		uint32_t module, param;
		uint16_t param_size, reserved;
		uint32_t version;
		uint16_t bits, lane, mono_stereo, ws_source;
		uint32_t rate;
		uint16_t format, reserved2;
	} __attribute__((packed)) i2s = { AFE_PORT_SEC_MI2S_RX, 32, { 0, 0, 0 }, 0x0001020C, 0x0001020D, 20, 0, 1, 16,
		                          2 /* the data line SD1: on this phone the amplifiers' input (lanes swapped) */, 1 /* stereo */,
		                          1 /* word select from the DSP */, 48000, 0, 0 };
	static const uint32_t pins_want[4] = { 0xcc, 0xcc, 0xd0, 0xc8 };       /* gpio 8 clock, 9 word select, 10 SD0, 11 SD1; 8 mA, no pull */
	struct { uint32_t block; char name[8]; } vote = { 2, "hakios" };
	uint16_t start[2] = { AFE_PORT_SEC_MI2S_RX, 0 };
	uint32_t pins_before[4] = { 0 }, handle = 0;
	bool voted = false, clocked, started = false, pins_set = false;
	vm_offset_t lpi = 0;

	say("adsp: step 6: the secondary I2S port (AFE %#x) run for %u s; the amplifiers stay in reset, nothing is played\n",
	    AFE_PORT_SEC_MI2S_RX, hold_seconds);
	if (apr_call(APR_SVC_AFE, 0, AFE_HW_VOTE, &vote, sizeof(vote)) && apr.last_opcode == 0x000100F5u) {
		voted = true;
		handle = apr.last_words[0];
	}
	say("adsp: AFE: the vote for LPASS's core (block 2): %s (answer %#x: %#x %#x)\n", voted ? "a handle" : "none; going on without",
	    apr.last_opcode, apr.last_words[0], apr.last_words[1]);
	clocked = afe_clock(true);
	if (clocked && afe_do("the port's format: I2S, 48 kHz, 16 bits, stereo, data on SD1", AFE_PORT_SEC_MI2S_RX, AFE_PORT_SET_PARAM_V2,
	    &i2s, sizeof(i2s))) {
		started = afe_do("the port started", AFE_PORT_SEC_MI2S_RX, AFE_PORT_START, start, sizeof(start));
	}
	if (started) {
		/* LPASS's pin controller answers only while its core's clocks run: now, with the port started (a read before hangs the bus) */
		lpi = ml_io_map(LPI_PA + 0x8000, 0x4000);
		if (lpi != 0) {
			uint32_t toggles[2] = { 0, 0 }, last[2] = { 0, 0 };

			pins_set = true;
			for (unsigned i = 0; i < 4; i++) {
				volatile uint32_t *cfg = (volatile uint32_t *)(lpi + 0x1000ul * i);

				pins_before[i] = *cfg;
				*cfg = pins_want[i];
				__asm__ volatile ("dsb sy" ::: "memory");
				say("adsp: LPI gpio%u: configuration %#x -> %#x, reads back %#x\n", 8 + i, pins_before[i], pins_want[i], *cfg);
			}
			/* do the clock and the word select move? 20000 looks at each pin's input bit, a few microseconds apart */
			for (unsigned n = 0; n < 20000; n++) {
				for (unsigned i = 0; i < 2; i++) {
					uint32_t now = *(volatile uint32_t *)(lpi + 0x1000ul * i + 4) & 1;

					toggles[i] += n != 0 && now != last[i];
					last[i] = now;
				}
			}
			say("adsp: LPI: in 20000 looks the bit clock (gpio8) changed %u times, the word select (gpio9) %u times: %s\n",
			    toggles[0], toggles[1], toggles[0] > 100 && toggles[1] > 2 ? "THE PORT'S CLOCKS RUN AT THE PINS" :
			    "no clocks seen at the pins");
		}
		if (with_tone && pins_set) {
			step_tone(darwin);
		} else if (with_amp && pins_set) {
			/*
			 * Step 7: the bottom speaker's amplifier (0x41) brought up on this clock at its lowest volume (-102 dB) with
			 * nothing played into the port: does it take its configuration, does its PLL lock to the bit clock, does it
			 * say its power-up is done. Silent. Then it is powered down and put back into reset.
			 */
			say("adsp: step 7: the amplifier at 0x41 on the port's clock, at -102 dB, no samples: silent\n");
			if (hakios_amp_prepare(0x41, -102)) {
				bool up = hakios_amp_start();

				say("adsp: THE AMPLIFIER %s\n", up ? "POWERED UP ON THE PORT'S CLOCK (see its PLL_LOCK line above)" :
				    "did NOT power up");
				sleep_ms(1000);
				hakios_amp_stop();
			}
		}
		sleep_ms(hold_seconds * 1000);
		glink_poll();
	}
	/* back, in the opposite order; each as far as it was done */
	if (pins_set) {
		for (unsigned i = 0; i < 4; i++) {
			*(volatile uint32_t *)(lpi + 0x1000ul * i) = pins_before[i];
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		say("adsp: LPI gpio 8 to 11 put back as they were\n");
	}
	if (started) {
		(void)afe_do("the port stopped", AFE_PORT_SEC_MI2S_RX, AFE_PORT_STOP, start, sizeof(start));
	}
	if (clocked) {
		(void)afe_clock(false);
	}
	if (voted) {
		uint32_t devote[2] = { 2, handle };

		(void)afe_do("the vote for LPASS's core given back", 0, AFE_HW_DEVOTE, devote, sizeof(devote));
	}
}

/*
 * ---- step 11: the headphones' path, a look (docs/PLAN-ios27.md phase 2b). Read only. ----
 * The 3.5 mm jack is the WCD937x's, fed over the RX SoundWire master (0x62ef0000) by bolero's RX macro
 * (rx-macro@62ee0000), whose two clocks the DSP gives out (Android's audio-ref-clk nodes rx_core_clk and
 * rx_npl_clk: AFE clocks 0x30e and 0x30f at 22.5792 MHz). The macro's registers are read only with both clocks
 * on (an access to a block without its clock may hang the bus); its registers are at 0x62ee0000 + (Android's
 * register - RX_START_OFFSET 0x1000), bolero-cdc-registers.h. The SoundWire master needs the macro's SWR clock,
 * which is the next step's: it is not touched here.
 */
#define AFE_CLK_RX_CORE         0x30eu
#define AFE_CLK_RX_NPL          0x30fu
#define RX_MACRO_PA             0x62ee0000ul

static bool
rx_clock(uint32_t id, bool enable)
{
	uint32_t body[12] = { 32, 0, 0, 0, 0x0001028F, 0x00010290, 20, 1 /* version */, id, 22579200,
		              1 /* attribute 1 (couple no), root 0 */, enable };
	char what[64];

	snprintf(what, sizeof(what), "the RX macro's clock %#x, 22.5792 MHz, %s", id, enable ? "on" : "off");
	return afe_do(what, 0, AFE_SVC_SET_PARAM, body, sizeof(body));
}

/*
 * The jack's driver (sm7150_jack.c) may touch LPASS's macros only while the DSP holds them on: the vote for block 3 and each
 * macro's two clocks. It asks for them from its own thread; the sound's thread, which alone speaks to the DSP, does it.
 */
static uint32_t macros_on, macros_handle;
static bool macros_voted, macros_ok;

static bool
macro_clock(uint32_t id, uint32_t hz, bool enable)
{
	uint32_t body[12] = { 32, 0, 0, 0, 0x0001028F, 0x00010290, 20, 1 /* version */, id, hz, 1 /* couple no, root 0 */, enable };
	char what[64];

	snprintf(what, sizeof(what), "a macro's clock %#x, %u Hz, %s", id, hz, enable ? "on" : "off");
	return afe_do(what, 0, AFE_SVC_SET_PARAM, body, sizeof(body));
}

/* Darwin's stream moved from the speaker's path to the headphones': the codec's DMA port and a path of its own, and back */

static bool
playback_route(uint32_t path)
{
	struct { uint32_t matrix, sessions; uint16_t session, paths, path[2]; } __attribute__((packed)) route = { 0, 1, 1, 1, { (uint16_t)path, 0 } };

	return basic_ok("the sound's stream moved to another path", APR_SVC_ADM, 0, ADM_ROUTE, &route, sizeof(route));
}

static void
headphones_down(void)
{
	uint16_t stop[2] = { AFE_PORT_HEADPHONES, 0 };

	if (headphones.routed) {
		(void)playback_route(headphones.speaker_id);
		headphones.routed = false;
	}
	if (headphones.path) {
		(void)basic_ok("the headphones' path closed", APR_SVC_ADM, (uint16_t)headphones.path_id, ADM_CLOSE, NULL, 0);
		headphones.path = false;
	}
	if (headphones.port) {
		(void)afe_do("the headphones' port stopped", AFE_PORT_HEADPHONES, AFE_PORT_STOP, stop, sizeof(stop));
		headphones.port = false;
	}
}

static bool
headphones_up(void)
{
	struct { uint32_t version, rate; uint16_t bits, format, channels, mask; } __attribute__((packed)) port = { 1, 48000, 16, 0, 2, 3 };
	struct { uint16_t flags, mode, endpoint1, endpoint2; uint32_t topology; uint16_t channels, bits; uint32_t rate; uint8_t channel_map[8]; }
	__attribute__((packed)) path = { 0, 1 /* playback */, AFE_PORT_HEADPHONES, 0xffff, 0x00010312 /* no processing */, 2, 16, 48000, { 1, 2 } };
	uint16_t start[2] = { AFE_PORT_HEADPHONES, 0 };

	headphones.port = afe_port_param("the headphones' port: 48 kHz, 16 bits, stereo", AFE_PORT_HEADPHONES, 0x0001020C, 0x000102B8, &port,
	    sizeof(port)) && afe_do("the headphones' port started", AFE_PORT_HEADPHONES, AFE_PORT_START, start, sizeof(start));
	if (headphones.port && apr_call(APR_SVC_ADM, AFE_PORT_HEADPHONES, ADM_OPEN, &path, sizeof(path)) && apr.last_opcode == 0x00010329u &&
	    apr.last_words[0] == 0) {
		headphones.path = true;
		headphones.path_id = apr.last_words[1] & 0xffff;
	}
	headphones.routed = headphones.path && playback_route(headphones.path_id);
	say("adsp: sound: %s\n", headphones.routed ? "to the headphones" : "NOT to the headphones");
	if (!headphones.routed) {
		headphones_down();
	}
	return headphones.routed;
}

static uint32_t macros_votes_said;

static void
macros_poll(void)
{
	static const struct { uint32_t id, hz; } clocks[4] = {
		{ 0x30c, 19200000 }, { 0x30d, 19200000 },       /* the TX macro's core and NPL clocks */
		{ AFE_CLK_RX_CORE, 22579200 }, { AFE_CLK_RX_NPL, 22579200 },
	};
	uint32_t asked = macros_asked, wanted = macros_wanted;

	if (asked == macros_done) {
		return;
	}
	__asm__ volatile ("dmb ish" ::: "memory");
	macros_ok = true;
	if (!(wanted & 4)) {
		if (voice.running && voice.ears) {
			voice_down();           /* the plug is out in a call: it goes on at the phone's own speakers (darwin_mode's loop) */
		}
		headphones_down();              /* (before the clocks its port runs on) */
	}
	if (wanted != 0 && !macros_voted) {
		struct { uint32_t block; char name[8]; } vote = { 3, "hakjack" };

		macros_voted = apr_call(APR_SVC_AFE, 0, AFE_HW_VOTE, &vote, sizeof(vote)) && apr.last_opcode == 0x000100F5u;
		macros_handle = apr.last_words[0];
		macros_ok = macros_voted;
		if (macros_votes_said < 2 || !macros_voted) {   /* (every jack_doze ms: said twice, then only when it fails) */
			say("adsp: AFE: the vote for LPASS's macros (block 3): %s\n", macros_voted ? "a handle" : "REFUSED");
		}
	}
	for (uint32_t i = 0; i < 4; i++) {
		bool on = (macros_on & 1u << i) != 0, want = (wanted & 1u << (i / 2)) != 0;

		if (want && !on && macros_ok) {
			macros_ok = macro_clock(clocks[i].id, clocks[i].hz, true);
			macros_on |= macros_ok ? 1u << i : 0;
		} else if (!want && on) {
			(void)macro_clock(clocks[i].id, clocks[i].hz, false);
			macros_on &= ~(1u << i);
		}
	}
	if ((wanted & 4) && macros_ok && !headphones.routed) {
		macros_ok = headphones_up();
	}
	if (wanted == 0 && macros_voted) {
		uint32_t devote[2] = { 3, macros_handle };

		if (macros_votes_said < 2) {
			macros_votes_said++;
			(void)afe_do("the vote for LPASS's macros given back", 0, AFE_HW_DEVOTE, devote, sizeof(devote));
		} else if (!apr_call(APR_SVC_AFE, 0, AFE_HW_DEVOTE, devote, sizeof(devote)) || apr.last_words[1] != 0) {
			say("adsp: AFE: the vote for LPASS's macros NOT given back (%#x, status %#x)\n", apr.last_opcode, apr.last_words[1]);
		}
		macros_voted = false;
	}
	__asm__ volatile ("dmb ish" ::: "memory");
	macros_done = asked;
}

bool hakios_lpass_macros(uint32_t which);
/* one caller at a time (the jack's thread): bit 0 the TX macro, bit 1 the RX macro, bit 2 the sound to the headphones, 0 nothing; false when not all were given */
bool
hakios_lpass_macros(uint32_t which)
{
	uint32_t ask;

	if (!darwin_mode) {
		return which == 0;      /* no thread of the sound's to ask the DSP */
	}
	macros_wanted = which;
	__asm__ volatile ("dmb ish" ::: "memory");
	ask = ++macros_asked;
	adsp_ring_self();
	for (int waited = 0; waited < 20000; waited += 5) {
		sleep_ms(5);
		if (macros_done == ask) {
			__asm__ volatile ("dmb ish" ::: "memory");
			return macros_ok;
		}
	}
	return false;
}

static void
step_hp_look(void)
{
	static const struct { uint32_t offset; const char *name; } regs[] = {
		{ 0x000, "TOP_CFG0" }, { 0x004, "TOP_CFG1" }, { 0x100, "CLK_RST_CTRL_MCLK_CONTROL" },
		{ 0x104, "CLK_RST_CTRL_FS_CNT_CONTROL" }, { 0x108, "CLK_RST_CTRL_SWR_CONTROL" },
	};
	struct { uint32_t block; char name[8]; } vote = { 3, "hakios" };   /* AFE_LPASS_CORE_HW_MACRO_BLOCK: the codec macros (2 is the AV timer: an SError on the macro) */
	uint32_t handle = 0;
	bool voted = false, core, npl;

	say("adsp: step 11: the headphones' path, a look: the RX macro's clocks and registers (read only)\n");
	if (apr_call(APR_SVC_AFE, 0, AFE_HW_VOTE, &vote, sizeof(vote)) && apr.last_opcode == 0x000100F5u) {
		voted = true;
		handle = apr.last_words[0];
	}
	say("adsp: AFE: the vote for LPASS's macros (block 3): %s\n", voted ? "a handle" : "none; going on without");
	core = rx_clock(AFE_CLK_RX_CORE, true);
	npl = core && rx_clock(AFE_CLK_RX_NPL, true);
	if (core && npl) {
		vm_offset_t rx = ml_io_map(RX_MACRO_PA, 0x1000);

		if (rx != 0) {
			for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
				uint32_t v = *(volatile uint32_t *)(rx + regs[i].offset);

				say("adsp: RX macro %-28s (+0x%03x) = %#x\n", regs[i].name, regs[i].offset, v);
			}
		}
	} else {
		say("adsp: the RX macro's clocks were not both given: its registers are not read\n");
	}
	if (npl) {
		(void)rx_clock(AFE_CLK_RX_NPL, false);
	}
	if (core) {
		(void)rx_clock(AFE_CLK_RX_CORE, false);
	}
	if (voted) {
		uint32_t devote[2] = { 3, handle };

		(void)afe_do("the vote for LPASS's core given back", 0, AFE_HW_DEVOTE, devote, sizeof(devote));
	}
	say("adsp: step 11 done\n");
}

static void
step_watch(uint32_t seconds, uint32_t steps)
{
	struct glink_msg version = { .cmd = 0, .param1 = 1, .param2 = 1 };
	bool up = false, linked = false, port_done = false;
	uint32_t valid_before = ~0u, values[16] = { 0 };

	for (uint32_t tick = 0; tick < seconds * 20; tick++) {
		uint32_t size = 0;
		struct smp2p_smem_item *in = smem_get(SMP2P_IN, &size);

		sleep_ms(50);
		if (in != NULL && size >= sizeof(*in)) {
			if (!up) {
				up = true;
				say("adsp: SMP2P: THE DSP'S ITEM (%u) IS THERE after %u ms: version %u, hosts %u -> %u, features %#x\n",
				    SMP2P_IN, tick * 50, in->version, in->local_pid, in->remote_pid, (uint32_t)in->features);
				kick(KICK_SMP2P);
			}
			for (uint32_t v = 0; v < in->valid_entries && v < 16; v++) {
				if (in->valid_entries != valid_before || in->entries[v].value != values[v]) {
					char name[17] = { 0 };

					memcpy(name, in->entries[v].name, 16);
					values[v] = in->entries[v].value;
					say("adsp: SMP2P: \"%s\" = %#x\n", name, values[v]);
				}
			}
			valid_before = in->valid_entries;
		}
		if (!linked) {
			uint32_t rx_size = 0;

			rx_fifo = smem_get(480, &rx_size);
			if (rx_fifo != NULL && rx_size >= FIFO_SIZE) {
				linked = true;
				say("adsp: GLINK: the DSP's FIFO is there after %u ms; our version sent\n", tick * 50);
				(void)tx(&version, sizeof(version));
			}
		} else {
			glink_poll();
			apr_step(steps);
			qrtr_step();
			if (steps >= 6 && !port_done && apr.received >= 2 && apr.intent_size != 0) {
				uint32_t hold = 3;

				PE_parse_boot_argn("adsp_hold", &hold, sizeof(hold));
				port_done = true;
				if (steps == 11) {
					step_hp_look();
				} else if (steps == 10) {
					uint32_t secs = 10;

					PE_parse_boot_argn("mic_secs", &secs, sizeof(secs));
					step_mic(MIN(secs, 120u));
				} else {
					step_port(MIN(hold, 30u), steps == 7, steps >= 8, steps >= 9);
				}
			}
		}
	}
	say("adsp: watched %u s: SMP2P %s, GLINK %s, %u channels opened by the DSP, %u APR packets received\n", seconds,
	    up ? "up" : "NOT up", linked ? "linked" : "NOT linked", channels, apr.received);
}

extern volatile bool hakios_mpss_started;       /* sm7150_mpss.c */
#define MODEM_SETTLE_S  5

static void
adsp_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t steps = 0, delay = 45, watch = 30, keep = 0;

	PE_parse_boot_argn("adsp", &steps, sizeof(steps));
	PE_parse_boot_argn("adsp_delay", &delay, sizeof(delay));
	PE_parse_boot_argn("adsp_watch", &watch, sizeof(watch));
	PE_parse_boot_argn("adsp_keep", &keep, sizeof(keep));
	PE_parse_boot_argn("sns", &sns_level, sizeof(sns_level));
	PE_parse_boot_argn("fastrpc", &rpc_level, sizeof(rpc_level));
	/*
	 * Not before the modem: it shares the rails and the always-on processor's mailboxes, and the DSP was only ever
	 * started after it. So: once TrustZone has started the modem (hakios_mpss_started) and MODEM_SETTLE_S more, or at
	 * once on a boot without it (mpss=0), and never later than adsp_delay. (The firmware's file is waited for by
	 * step_look itself.)
	 */
	{
		uint32_t mpss = 0, waited_ms = 0;
		bool with_modem = PE_parse_boot_argn("mpss", &mpss, sizeof(mpss)) && mpss != 0;
		uint64_t now, ns;

		while (with_modem && !hakios_mpss_started && waited_ms < delay * 1000) {
			sleep_ms(500);
			waited_ms += 500;
		}
		if (with_modem && hakios_mpss_started) {
			sleep_ms(MODEM_SETTLE_S * 1000);
		} else if (with_modem) {
			say("adsp: the modem was not started in %u s (adsp_delay): the DSP starts anyway\n", delay);
		}
		now = mach_absolute_time();
		absolutetime_to_nanoseconds(now, &ns);
		say("adsp: starting %llu s after the kernel (%s)\n", ns / NSEC_PER_SEC,
		    !with_modem ? "no modem on this boot" : hakios_mpss_started ? "the modem started" : "the wait's end");
	}
	say("adsp: the audio DSP of the SM7150, steps 1 to %u\n", steps);
	if (step_look() && steps >= 2 && step_ours() && steps >= 3 && step_start() && steps >= 4) {
		step_watch(watch, steps);
	}
	if (!keep) {
		adsp_shutdown("the steps are over");
	}
	say("adsp: done\n");
	thread_terminate(current_thread());
}

/* Called by loader_return() on the way back to the loader: the amplifiers into reset, then the DSP shut down by TrustZone. */
void hakios_adsp_sm7150_quiesce(void);
void
hakios_adsp_sm7150_quiesce(void)
{
	uint64_t answer = 0;

	say_nothing = true;
	hakios_amp_quiesce();
	if (dsp_started) {
		(void)scm("shutdown at the run's end", SCM_64 | SCM_SIP | SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_ADSP, 0, 0, &answer);
		dsp_started = false;
	}
}

static thread_call_t adsp_call;

static void
adsp_go(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	thread_t thread;
	uint32_t steps = 0;

	if (!hakios_board_has(HAKIOS_HAS_WIFI_WCN3990)) {
		return;         /* (the Pixel 4a's parts: the WCN3990 board is the SM7150 phone, the 16.5 port's) */
	}
	if (PE_parse_boot_argn("adsp", &steps, sizeof(steps)) && steps != 0 &&
	    kernel_thread_start(adsp_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

__startup_func
static void
hakios_adsp_sm7150_init(void)
{
	uint64_t deadline;

	adsp_call = thread_call_allocate(adsp_go, NULL);
	clock_interval_to_deadline(3, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(adsp_call, deadline);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hakios_adsp_sm7150_init);
