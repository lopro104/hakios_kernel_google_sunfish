/* Part of the loader (included by loader.c, not compiled alone): the writer of the Apple-format device tree. */
/* ------------------------------------------------------------------------ */
/* Apple device tree writer                                                 */
/*                                                                          */
/* node := u32 nProperties, u32 nChildren, props[], children[]              */
/* prop := char name[32], u32 length, value padded to 4 bytes               */

struct dt_writer {
	uint8_t *base, *cur;
	uint8_t *end;         /* the room's end (0: no limit); what would go past it is not written */
	uint32_t *counts[16]; /* [depth] -> {nProperties, nChildren} of the open node */
	int depth;
	int overflow;         /* something did not fit: the tree is not to be used (run.c does not start the kernel) */
};

static uint32_t dt_spare[2]; /* (the counts of a node that did not fit, so that its properties count somewhere) */

/* Room for N more bytes; when there is none, the writer says so for good */
static int
dt_room(struct dt_writer *w, uint64_t n)
{
	if (!w->overflow && w->end != 0 && (uint64_t)(w->end - w->cur) < n) {
		w->overflow = 1;
	}
	return !w->overflow;
}

static void
dt_prop(struct dt_writer *w, const char *name, const void *data, uint32_t len)
{
	if (!dt_room(w, 36 + (((uint64_t)len + 3) & ~3ULL))) {
		return;
	}
	memset(w->cur, 0, 32);
	memcpy(w->cur, name, str_len(name));
	*(uint32_t *)(w->cur + 32) = len;
	memset(w->cur + 36, 0, (len + 3) & ~3u);
	memcpy(w->cur + 36, data, len);
	w->cur += 36 + ((len + 3) & ~3u);
	w->counts[w->depth - 1][0]++;
}

static void
dt_prop_str(struct dt_writer *w, const char *name, const char *value)
{
	dt_prop(w, name, value, (uint32_t)str_len(value) + 1);
}

static void
dt_prop_u32(struct dt_writer *w, const char *name, uint32_t value)
{
	dt_prop(w, name, &value, sizeof(value));
}

static void
dt_prop_u64(struct dt_writer *w, const char *name, uint64_t value)
{
	dt_prop(w, name, &value, sizeof(value));
}

/* Seconds since 1970 by the firmware's real-time clock, or 0 when it has none or it is not set. */
static uint64_t
firmware_epoch(void)
{
	static const uint16_t before_month[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
	struct efi_time t;
	uint64_t days;

	if (ST->rt == NULL || ST->rt->get_time == NULL || EFI_ERROR(ST->rt->get_time(&t, NULL)) ||
	    t.year < 2024 || t.year > 2099 || t.month < 1 || t.month > 12) {
		return 0;
	}
	days = (uint64_t)(t.year - 1970) * 365 + (t.year - 1969) / 4 + before_month[t.month - 1] + (t.day - 1);
	if (t.month > 2 && t.year % 4 == 0) {
		days++;
	}
	uint64_t secs = days * 86400 + (uint64_t)t.hour * 3600 + (uint64_t)t.minute * 60 + t.second;
	if (t.timezone != 0x7FF) {
		secs += (int64_t)t.timezone * 60;       /* local time = UTC - timezone */
	}
	return secs;
}

/* A string in a field of fixed size, the rest zeros. */
static void
dt_prop_padded(struct dt_writer *w, const char *name, const char *value, uint32_t size)
{
	uint8_t field[64];

	memset(field, 0, sizeof(field));
	memcpy(field, value, str_len(value));
	dt_prop(w, name, field, size);
}

/*
 * Properties copied from the iPhone's device tree (identity.h), but one: the iPhone X's display is a
 * wide-gamut one ("artwork-display-gamut" P3), and with it Darwin takes the screen for one that shows
 * extended colour (MobileGestalt's HasExtendedColorDisplay): WebKit then draws a page's tiles into
 * surfaces of ten bits a colour ('w30r', 'b3a8'), which neither the kernel's surfaces nor the window
 * server's renderer here do (eight bits, BGRA), and every page comes out black. Here the screen is
 * what the framebuffer is: sRGB.
 */
static int gamut_p3;    /* boot-arg gamut=p3 (a test): the iPhone's own "P3" left in place */
/*
 * boot-arg artwork_subtype=N: /product's "artwork-device-subtype" N instead of the iPhone's (its screen's height:
 * 1792 for the iPhone 11). MobileGestalt answers ArtworkDeviceSubType from it, and SpringBoard lays the screen out
 * for that device: 2556 is the iPhone 14 Pro's, with the Dynamic Island. 0: the iPhone's own.
 */
static uint32_t artwork_subtype;
/*
 * boot-arg baseband=1 (the kernel's QMI bridge, iokit/Kernel/QcomBaseband.cpp): the modem is a Qualcomm one, as the
 * iPhone 12's (iPhone13,2, the same iOS build) is: /product's "baseband-chipset" mav20 instead of the iPhone 11's
 * Intel ice19, and a /baseband node (run.c). ABM chooses its QMI baseband manager by the chipset; MobileGestalt's
 * HasBaseband is whether a node named "baseband" is there, and without it CommCenter runs as on a Wi-Fi-only device.
 * The board's name, the root's first "compatible" (MobileGestalt's HWModelStr), stays the iPhone 11's: the audio
 * server's tunings and more are found by it. The radio's software, which picks its driver stack by it (N104AP is an
 * Intel modem's), gets the iPhone 12's, D53gAP, from a library inside it (components/telephony/inject_board.c).
 * boot-arg baseband_board=1 gives that name to everybody, as it was until 2026-12-17.
 */
static int baseband_qcom;
static int baseband_board;

static void
dt_identity(struct dt_writer *w, const struct identity_prop *props, uint32_t count, const unsigned char *data)
{
	for (uint32_t i = 0; i < count; i++) {
		if (str_eq(props[i].name, "artwork-display-gamut") && !gamut_p3) {
			dt_prop(w, props[i].name, "sRGB", 5);
			continue;
		}
		if (str_eq(props[i].name, "compatible") && baseband_qcom && baseband_board && w->depth == 1) {
			/* the root's: its first string replaced, the rest ("iPhone12,1", "AppleARM") kept */
			static const char board[] = "D53gAP";
			const char *old = (const char *)data + props[i].offset;
			uint32_t first = (uint32_t)str_len(old) + 1;
			char v[96];

			if (first <= props[i].length && props[i].length - first + sizeof(board) <= sizeof(v)) {
				memcpy(v, board, sizeof(board));
				memcpy(v + sizeof(board), old + first, props[i].length - first);
				dt_prop(w, props[i].name, v, (uint32_t)(sizeof(board) + props[i].length - first));
				continue;
			}
		}
		if (str_eq(props[i].name, "baseband-chipset") && baseband_qcom) {
			dt_prop(w, props[i].name, "mav20", 6);
			continue;
		}
		if (str_eq(props[i].name, "artwork-device-subtype") && artwork_subtype != 0 && props[i].length == 4) {
			uint8_t v[4] = { (uint8_t)artwork_subtype, (uint8_t)(artwork_subtype >> 8), (uint8_t)(artwork_subtype >> 16),
			    (uint8_t)(artwork_subtype >> 24) };

			dt_prop(w, props[i].name, v, 4);
			continue;
		}
		dt_prop(w, props[i].name, data + props[i].offset, props[i].length);
	}
}

/* One property of those copied from the iPhone's device tree, by name. */
static void
dt_identity_one(struct dt_writer *w, const struct identity_prop *props, uint32_t count, const unsigned char *data, const char *name)
{
	for (uint32_t i = 0; i < count; i++) {
		if (str_eq(props[i].name, name)) {
			dt_prop(w, props[i].name, data + props[i].offset, props[i].length);
		}
	}
}

static void
dt_begin(struct dt_writer *w, const char *name)
{
	if (w->depth > 0) {
		w->counts[w->depth - 1][1]++;
	}
	if (!dt_room(w, 8)) {
		w->counts[w->depth++] = dt_spare;
		return;
	}
	w->counts[w->depth++] = (uint32_t *)w->cur;
	memset(w->cur, 0, 8);
	w->cur += 8;
	dt_prop_str(w, "name", name);
}

static void
dt_end(struct dt_writer *w)
{
	w->depth--;
}
