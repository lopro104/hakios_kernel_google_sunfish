/* Part of the loader (included by loader.c, not compiled alone): the kernel on another core: started through the firmware's power interface, watched. */
/* For the record: how much the kernel on the other core has logged so far, and the end of it. */
static void
note_kernel_progress(const struct kernel_live *live, uint64_t slide, uint64_t seconds)
{
	const char *log;
	uint32_t len, from;

	if (live == NULL) {
		print("%d s\n", seconds);
		return;
	}
	log = (const char *)(live->log + slide);
	/* its first words are written with the caches off: look at memory */
	flush_dcache(live->log_len + slide, live->log_len + slide + 4);
	len = *(volatile uint32_t *)(live->log_len + slide);
	if (len > live->log_head + live->log_ring) {
		len = 0;
	}
	from = len > 240 ? len - 240 : 0;
	flush_dcache((uint64_t)(uintptr_t)log + from, (uint64_t)(uintptr_t)log + len);
	flush_dcache((uint64_t)(uintptr_t)&live->crumb, (uint64_t)(uintptr_t)&live->crumb + 8);
	print("%d s: the kernel has logged %d bytes, heartbeat %d, crumb %d; the last of it:\n", seconds, (uint64_t)len,
	    live->heartbeat, *(volatile uint64_t *)&live->crumb);
	for (uint32_t i = from; i < len; i++) {
		put_char(log[i] >= 0x20 && log[i] < 0x7f ? log[i] : log[i] == '\n' ? '\n' : '.');
	}
	print("\n");
}

/*
 * The generic timer's event stream on this core: a WFE event every 2^(EVNTI+1) counter ticks (EVNTI 9: 1024
 * ticks, 53 us at 19.2 MHz), so the watch loop waits in WFE instead of spinning at full clock for as long as
 * the kernel runs (the core and its cluster never idled). The kernel's SEV after a block request (board/ufs.c)
 * wakes it at once; USB and the rest are looked at within a few event periods.
 */
static void
event_stream_on(uint64_t evnti)         /* an event each 2^(evnti + 1) counts: 9 is 53 us at 19.2 MHz, 15 (the most) 3.4 ms */
{
	const uint64_t bits = (1ull << 2) | (evnti << 4);    /* EVNTEN, EVNTDIR 0, EVNTI */
	uint64_t el, v;

	__asm__ volatile ("mrs %0, CurrentEL" : "=r" (el));
	if (((el >> 2) & 3) == 2) {
		__asm__ volatile ("mrs %0, cnthctl_el2" : "=r" (v));      /* (EVNTEN/EVNTI sit at the same bits) */
		v = (v & ~0xf4ull) | bits;
		__asm__ volatile ("msr cnthctl_el2, %0\n\tisb" : : "r" (v));
	} else {
		__asm__ volatile ("mrs %0, cntkctl_el1" : "=r" (v));
		v = (v & ~0xf4ull) | bits;
		__asm__ volatile ("msr cntkctl_el1, %0\n\tisb" : : "r" (v));
	}
}

/*
 * The system sleeps and its kernel lets this core be powered down (kernel_live's park_timer): down until its timer's
 * frame has run out, PARK_SECONDS from now or at once when the kernel wants this core back, and then one round of the watch
 * loop -- so that a kernel that hangs asleep is still found out (SILENCE_SECONDS; it beats every ten seconds). The frame is
 * one of a core that the kernel has switched off; the kernel takes it back once `parked' says 0. The interrupt is only to
 * bring the core up: it is never taken, this core has them masked and the group is off again before the loop goes on.
 */
#define PARK_SECONDS            5
#define PARK_MISSES_MOST        20
#define FRAME_CNTP_TVAL         0x28
#define FRAME_CNTP_CTL          0x2c

static int
may_park(const struct kernel_live *live)
{
	uint64_t el;

	__asm__ volatile ("mrs %0, CurrentEL" : "=r" (el));
	return live->magic6 == KERNEL_LIVE_MAGIC6 && live->park_timer != 0 && ((el >> 2) & 3) == 1;
}

/* false: the firmware does not do it, or something pending keeps bringing the core back: not again in this sleep */
static int
park_core(struct kernel_live *live)
{
	static uint64_t context[32] __attribute__((aligned(64)));
	static unsigned misses;
	const uint64_t frame = live->park_timer;
	uint64_t pmr;
	int64_t rc = 0;

	live->parked = 1;
	*(volatile uint32_t *)(frame + FRAME_CNTP_TVAL) = (uint32_t)(PARK_SECONDS * READ_SYSREG(CNTFRQ_EL0));
	*(volatile uint32_t *)(frame + FRAME_CNTP_CTL) = 1;
	__asm__ volatile ("dsb sy" ::: "memory");
	/* (looked at after the frame is set: a kernel that is waking has written this first, and then the frame) */
	if (*(volatile uint64_t *)&live->asleep != 0) {
		pmr = READ_SYSREG(S3_0_C4_C6_0);                /* ICC_PMR_EL1 */
		__asm__ volatile ("msr S3_0_C4_C6_0, %0" : : "r" ((uint64_t)0xff));
		__asm__ volatile ("msr S3_0_C12_C12_7, %0\nisb" : : "r" ((uint64_t)1));         /* ICC_IGRPEN1_EL1 */
		rc = core_suspend(context, live->park_state);
		__asm__ volatile ("msr S3_0_C12_C12_7, %0\nisb" : : "r" ((uint64_t)0));
		__asm__ volatile ("msr S3_0_C4_C6_0, %0\nisb" : : "r" (pmr));
		if (rc == 1) {
			live->parks++;
			misses = 0;
		} else {
			live->park_misses++;
			live->park_rc = rc;
			misses++;
		}
	}
	*(volatile uint32_t *)(frame + FRAME_CNTP_CTL) = 0;
	(void)*(volatile uint32_t *)(frame + FRAME_CNTP_CTL);
	__asm__ volatile ("dsb sy" ::: "memory");
	if (rc < 0 || misses >= PARK_MISSES_MOST) {
		misses = 0;
		return 0;
	}
	return 1;
}

/* A call of the firmware's power interface, the way this platform makes them. */
static int64_t
psci_call(uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3)
{
	int64_t status;

	if (PLAT->psci_hvc) {
		register uint64_t x0 __asm__("x0") = function;
		register uint64_t x1 __asm__("x1") = a1;
		register uint64_t x2 __asm__("x2") = a2;
		register uint64_t x3 __asm__("x3") = a3;

		__asm__ volatile ("hvc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3)
                        : : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
		status = (int64_t)x0;
	} else {
		smc_x3 = a3;
		status = (int64_t)smc_call(function, a1, a2, NULL, NULL);
		smc_x3 = 0;
	}
	return status;
}

/*
 * Run the kernel on the core with that MPIDR and wait until it is back. Returns 0 when it has
 * been and gone (the caller goes on as after loader_return_stub), a negative number if the
 * firmware refused to start the core, OTHER_CPU_NOT_STARTED, or OTHER_CPU_HUNG: then the kernel
 * is still sitting on that core, but what it logged is there to be read (loader_ctx, as after a
 * return). `live` is where the kernel shows its signs of life, if it has such a place;
 * `budget` is how many seconds it has said it will run.
 */
static int64_t
run_on_other_cpu(uint64_t mpidr, uint64_t entry, uint64_t boot_args_pa, const struct kernel_live *live, uint64_t slide,
    uint64_t budget)
{
	uint64_t daif = 0, group1 = 0, started, last_pet, last_battery, last_beat_at, last_beat = 0, noted = 0;
	int64_t status;
	int arrived = 0, watching_only = 0, asleep = 0, parks = 0;

	running_live = live;
	running_slide = slide;
	other_cpu_start.entry = entry;
	other_cpu_start.boot_args = boot_args_pa;
	other_cpu_start.probe_keys_pa = g_probe_keys_pa;                 /* hakios probe inputs */
	other_cpu_probe_key0 = other_cpu_probe_key1 = other_cpu_probe_autia = 0;
	other_cpu_stage = 0;
	other_cpu_done = 0;
	psci_by_hvc = PLAT->psci_hvc;
	/* that core starts with its caches off: all it reads must be in memory, not in this core's cache */
	clean_dcache((uint64_t)(uintptr_t)&other_cpu_probe_key0, (uint64_t)(uintptr_t)&other_cpu_probe_key0 + 8);
	clean_dcache((uint64_t)(uintptr_t)&other_cpu_probe_key1, (uint64_t)(uintptr_t)&other_cpu_probe_key1 + 8);
	clean_dcache((uint64_t)(uintptr_t)&other_cpu_probe_autia, (uint64_t)(uintptr_t)&other_cpu_probe_autia + 8);
	clean_dcache((uint64_t)(uintptr_t)&other_cpu_start, (uint64_t)(uintptr_t)&other_cpu_start + sizeof(other_cpu_start));
	clean_dcache((uint64_t)(uintptr_t)&other_cpu_stage, (uint64_t)(uintptr_t)&other_cpu_stage + 8);
	clean_dcache((uint64_t)(uintptr_t)&other_cpu_done, (uint64_t)(uintptr_t)&other_cpu_done + 8);
	clean_dcache((uint64_t)(uintptr_t)&psci_by_hvc, (uint64_t)(uintptr_t)&psci_by_hvc + 8);
	clean_dcache((uint64_t)(uintptr_t)&other_cpu_entry, (uint64_t)(uintptr_t)&other_cpu_entry + 0x1000);
	for (int k = 0; k < 8; k++) {
		secondary_probe[k] = 0;
	}
	clean_dcache((uint64_t)(uintptr_t)secondary_probe, (uint64_t)(uintptr_t)secondary_probe + sizeof(secondary_probe));
	/* what the kernel's other cores read with their caches off on the way in (secondary_cpu_entry) */
	clean_dcache((uint64_t)(uintptr_t)&secondary_cpu_entry, (uint64_t)(uintptr_t)&secondary_cpu_entry + 0x100);
	clean_dcache((uint64_t)(uintptr_t)&g_probe_keys_pa, (uint64_t)(uintptr_t)&g_probe_keys_pa + 8);
	clean_dcache((uint64_t)(uintptr_t)loader_ctx, (uint64_t)(uintptr_t)loader_ctx + 64);
	clean_dcache((uint64_t)(uintptr_t)loader_ctx, (uint64_t)(uintptr_t)loader_ctx + sizeof(loader_ctx));

	/* the last argument arrives in that core's x0 */
	status = psci_call(PSCI_CPU_ON, mpidr, (uint64_t)(uintptr_t)&other_cpu_entry, (uint64_t)(uintptr_t)&other_cpu_start);

	started = last_pet = last_battery = last_beat_at = READ_SYSREG(CNTVCT_EL0);
	print("core %x: the firmware answers %d to the request to start it\n", mpidr, (uint64_t)status);
	event_stream_on(9);
	if (PLAT->log_other_cpu) {
		flush_log();
	}
	while (status == 0) {
		/*
		 * The first seconds are the ones in which a new arrangement goes wrong, and a machine
		 * that resets takes this loader's memory with it: where there is storage for the log,
		 * what the kernel is seen to do goes there as it happens. That needs UEFI's services,
		 * so until NOTE_SECONDS are over this core keeps its interrupts.
		 */
		if (!watching_only && seconds_since(started) >= noted + 2) {
			noted = seconds_since(started);
			if (PLAT->log_other_cpu) {
				if (!arrived) {
					print("%d s: the core has not arrived\n", noted);
				} else {
					note_kernel_progress(live, slide, noted);
				}
				flush_log();
			}
		}
		/*
		 * After that this core only watches: no interrupts (the kernel reprograms the interrupt
		 * controller's shared half; UEFI's handlers had better not run on top of that for long).
		 */
		if (!watching_only && seconds_since(started) >= NOTE_SECONDS) {
			watching_only = 1;
			daif = READ_SYSREG(DAIF);
			__asm__ volatile ("msr daifset, #0xf");
			group1 = READ_SYSREG(S3_0_C12_C12_7);          /* ICC_IGRPEN1_EL1 */
			__asm__ volatile ("msr S3_0_C12_C12_7, %0\nisb" : : "r" ((uint64_t)0));
		}
		/* both are written by a core with its caches off: look at memory, not at our copy */
		flush_dcache((uint64_t)(uintptr_t)&other_cpu_done, (uint64_t)(uintptr_t)&other_cpu_done + 8);
		if (other_cpu_done) {
			/* what the kernel returned, written the same way */
			flush_dcache((uint64_t)(uintptr_t)&loader_ctx[CTX_LOG_PA], (uint64_t)(uintptr_t)&loader_ctx[CTX_KSP + 1]);
			break;
		}
		if (!arrived) {
			flush_dcache((uint64_t)(uintptr_t)&other_cpu_stage, (uint64_t)(uintptr_t)&other_cpu_stage + 8);
			arrived = other_cpu_stage != 0;
			if (!arrived && seconds_since(started) >= START_SECONDS) {
				status = OTHER_CPU_NOT_STARTED;
			}
		}
		/*
		 * The watchdog is this core's to feed for as long as the kernel is expected to run:
		 * the kernel does it too, but whether that counts from another core is not known.
		 * After that a kernel that neither returns nor hangs visibly meets the watchdog.
		 */
		if (wdt_armed && seconds_since(last_pet) >= 5 && seconds_since(started) < budget + 60) {
			wdt_pet();
			last_pet = READ_SYSREG(CNTVCT_EL0);
		}
		/* Qualcomm's UEFI charger stack owns the PMIC/GLINK side; keep XNU's cache live. */
		if (charger_enabled && seconds_since(last_battery) >= 5 && hc_list_is_uefis()) {
			/* (not while the kernel's own transfer list is in: Qualcomm's DXEs are not to touch the storage) */
			charger_poll();
			last_battery = READ_SYSREG(CNTVCT_EL0);
		}
		if (arrived && live != NULL) {
			if (live->heartbeat != last_beat) {
				last_beat = live->heartbeat;
				last_beat_at = READ_SYSREG(CNTVCT_EL0);
			} else if (seconds_since(last_beat_at) >= SILENCE_SECONDS) {
				log_of_hung_kernel(live, slide);
				status = OTHER_CPU_HUNG;
			}
			/*
			 * ... or beats and never comes back: its way out (the drivers stopped, the store saved) has bounds of its own,
			 * but locks a stuck thread may hold. Its time and three minutes for the way out, then it is taken for hung.
			 */
			if (status == 0 && budget != 0 && seconds_since(started) >= budget + OVERDUE_SECONDS) {
				print("the kernel's time was %d s, and %d s later it has not come back: taken for hung\n", (uint64_t)budget,
				    (uint64_t)OVERDUE_SECONDS);
				log_of_hung_kernel(live, slide);
				status = OTHER_CPU_HUNG;
			}
		}
		if (block_enabled) {
			block_poll();
		}
		usb_poll_command();
		/* the system sleeps: this core, the only one left with something to do, looks some 300 times a second and not 19000 */
		if (watching_only && live != NULL && asleep != (live->magic5 == KERNEL_LIVE_MAGIC5 && live->asleep != 0)) {
			asleep = !asleep;
			event_stream_on(asleep ? 15 : 9);
			parks = asleep && may_park(live);
			if (!asleep && live->magic6 == KERNEL_LIVE_MAGIC6) {
				((struct kernel_live *)(uintptr_t)live)->parked = 0;    /* (the frame is the kernel's again) */
			}
		}
		if (asleep && parks) {
			parks = park_core((struct kernel_live *)(uintptr_t)live);
		} else if (asleep) {
			__asm__ volatile ("wfe" ::: "memory");
		} else if (block_enabled) {
			/*
			 * The pause is spent looking at the kernel's mailbox: with one look a pass, a
			 * request waited 60-75 us on average before this core noticed it, more than a
			 * 4 KB ReadBlocks takes (27 us). Same length of pause as below.
			 */
			for (int k = 0; k < 64; k++) {
				block_poll();
				__asm__ volatile ("wfe" ::: "memory");  /* the kernel's SEV after a request, or the event stream */
			}
		} else {
			for (int k = 0; k < 8; k++) {
				__asm__ volatile ("wfe" ::: "memory");
			}
		}
	}
	running_live = NULL;

	if (watching_only) {
		__asm__ volatile ("msr S3_0_C12_C12_7, %0\nisb" : : "r" (group1));
		__asm__ volatile ("msr daif, %0" : : "r" (daif));
	}
	/* hakios: report the core-200 PAC probe (written by the stub with its caches off) */
	flush_dcache((uint64_t)(uintptr_t)&other_cpu_probe_key0, (uint64_t)(uintptr_t)&other_cpu_probe_key0 + 8);
	flush_dcache((uint64_t)(uintptr_t)&other_cpu_probe_key1, (uint64_t)(uintptr_t)&other_cpu_probe_key1 + 8);
	flush_dcache((uint64_t)(uintptr_t)&other_cpu_probe_autia, (uint64_t)(uintptr_t)&other_cpu_probe_autia + 8);
	print("pac: CORE200-PROBEv6 pacib_zero=%x pacib_real=%x pacia_zero=%x (fault lr 1aac2370073e3604)\n",
	    other_cpu_probe_key0, other_cpu_probe_key1, other_cpu_probe_autia);
	return status;
}
