/* Part of the loader (included by loader.c, not compiled alone): this unit's identity, from one seed. */
/*
 * This unit's identity: what the factory gives each phone and iBoot reads out of it -- the serial number,
 * the logic board's serial number, the chip's unique ID (ECID), the Wi-Fi and Bluetooth addresses, the
 * hash of the boot manifest. MobileGestalt builds the device's identifier (UDID) from them, and waits for
 * ever where one is missing.
 *
 * All of them come from one 64-bit seed, so that a phone keeps its identity from one boot to the next when
 * it is given the same seed (boot argument identity=<16 hex digits>; tools/identity.py makes one and keeps
 * it), and two phones given different seeds never share one. Without a seed the loader takes a random one,
 * and the phone is another device at every boot.
 *
 * Each value has the form a real one has:
 *   serial number   10 characters, digits and capital letters without I and O (the randomised serial
 *                   numbers Apple has given its devices since 2021)
 *   MLB serial      17 characters of the same alphabet
 *   ECID            a 52-bit number, never 0
 *   addresses       6 bytes, unicast and locally administered (bit 1 of the first byte set, bit 0 clear):
 *                   no maker's prefix is claimed
 *   manifest hash   48 bytes, the length of a SHA-384
 */
#define UNIT_SERIAL_LENGTH      10
#define UNIT_MLB_LENGTH         17

struct unit_identity {
	uint64_t seed;
	char serial[UNIT_SERIAL_LENGTH + 1];
	char mlb[UNIT_MLB_LENGTH + 1];
	uint64_t ecid;
	uint8_t wifi_address[6], bluetooth_address[6];
	uint8_t manifest_hash[48];
};

/* SplitMix64: a 64-bit seed spread over as many well-mixed 64-bit values as are drawn */
static uint64_t
unit_next(uint64_t *state)
{
	uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);

	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}

static void
unit_characters(uint64_t *state, char *out, unsigned count)
{
	static const char alphabet[] = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ";       /* 34: no I, no O */

	for (unsigned i = 0; i < count; i++) {
		out[i] = alphabet[unit_next(state) % (sizeof(alphabet) - 1)];
	}
	out[count] = '\0';
}

static void
unit_address(uint64_t *state, uint8_t address[6])
{
	uint64_t r = unit_next(state);

	for (unsigned i = 0; i < 6; i++) {
		address[i] = (uint8_t)(r >> (8 * i));
	}
	address[0] = (uint8_t)((address[0] & ~3u) | 2u);       /* unicast, locally administered */
}

static void
unit_from_seed(uint64_t seed, struct unit_identity *id)
{
	uint64_t state = seed;

	memset(id, 0, sizeof(*id));
	id->seed = seed;
	unit_characters(&state, id->serial, UNIT_SERIAL_LENGTH);
	unit_characters(&state, id->mlb, UNIT_MLB_LENGTH);
	id->ecid = (unit_next(&state) & 0x000fffffffffffffULL) | 0x0001000000000000ULL;
	unit_address(&state, id->wifi_address);
	unit_address(&state, id->bluetooth_address);
	if (id->bluetooth_address[5] == id->wifi_address[5]) {
		id->bluetooth_address[5] ^= 1;          /* (never the Wi-Fi's) */
	}
	for (unsigned i = 0; i < sizeof(id->manifest_hash); i += 8) {
		uint64_t r = unit_next(&state);

		for (unsigned j = 0; j < 8; j++) {
			id->manifest_hash[i + j] = (uint8_t)(r >> (8 * j));
		}
	}
}

/* identity=<16 hex digits> among the boot arguments: the seed it gives, 1; none or not 16 hex digits, 0 */
static int
unit_seed_from_args(const char *args, uint64_t *seed)
{
	static const char key[] = "identity=";

	for (const char *c = args; *c; c++) {
		uint64_t value = 0;
		unsigned digits = 0, k = 0;

		while (key[k] != '\0' && c[k] == key[k]) {
			k++;
		}
		if ((c != args && c[-1] != ' ') || key[k] != '\0') {
			continue;
		}
		for (c += sizeof(key) - 1; *c && *c != ' '; c++, digits++) {
			unsigned d = *c >= '0' && *c <= '9' ? (unsigned)(*c - '0') : *c >= 'a' && *c <= 'f' ? (unsigned)(*c - 'a' + 10) :
			    *c >= 'A' && *c <= 'F' ? (unsigned)(*c - 'A' + 10) : 16u;

			if (d == 16) {
				return 0;
			}
			value = value << 4 | d;
		}
		if (digits != 16) {
			return 0;
		}
		*seed = value;
		return 1;
	}
	return 0;
}

/*
 * The phone's own Bluetooth address, as its bootloader gives it to Android (the 16.5 loader's abl_address): bt_addr
 * in /chosen/cdt/cdb2 of the device tree ABL hands over -- U-Boot passes it on as the EFI table b1b621d5-... -- the
 * text "AA:BB:CC:DD:EE:FF", or androidboot.btmacaddr= in its /chosen/bootargs. The six bytes in the order written
 * when it is there. Never printed. It goes to the kernel as /chosen/hakios-bluetooth-address (run.c), apart from
 * mac-address-bluetooth0, which MobileGestalt makes the device's identifier from and which stays this unit's own.
 */
static int starts_with(const char *s, const char *prefix);

static uint32_t
unit_be32_at(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static int __attribute__((unused))
abl_address(const char *cdb2_name, const char *cmdline_key, uint8_t out[6])
{
	const uint8_t *fdt = NULL;

	for (uint64_t i = 0; ST->tables != NULL && i < ST->nr_tables && i < 32; i++) {
		const efi_guid *g = &ST->tables[i].guid;

		if (g->a == 0xb1b621d5u && g->b == 0xf19c && g->c == 0x41a5 && g->d[0] == 0x83 && g->d[1] == 0x0b && g->d[7] == 0xe0) {
			fdt = (const uint8_t *)ST->tables[i].table;
		}
	}
	if (fdt == NULL || unit_be32_at(fdt) != 0xd00dfeedu) {
		return 0;
	}
	uint32_t total = unit_be32_at(fdt + 4), off_struct = unit_be32_at(fdt + 8), off_strings = unit_be32_at(fdt + 12);
	const uint8_t *p = fdt + off_struct, *end = fdt + total;
	int depth = 0, in_chosen = 0, in_cdt = 0, in_cdb2 = 0;

	while (p + 4 <= end) {
		uint32_t token = unit_be32_at(p);

		p += 4;
		if (token == 1) {                       /* BEGIN_NODE: a name, padded to 4 */
			const char *name = (const char *)p;
			uint64_t len = str_len(name);

			depth++;
			if (depth == 2) {
				in_chosen = len == 6 && starts_with(name, "chosen");
			} else if (depth == 3) {
				in_cdt = in_chosen && len == 3 && starts_with(name, "cdt");
			} else if (depth == 4) {
				in_cdb2 = in_cdt && len == 4 && starts_with(name, "cdb2");
			}
			p += (len + 1 + 3) & ~3ull;
		} else if (token == 2) {                /* END_NODE */
			if (depth == 2) {
				in_chosen = 0;
			} else if (depth == 3) {
				in_cdt = 0;
			} else if (depth == 4) {
				in_cdb2 = 0;
			}
			depth--;
		} else if (token == 3) {                /* PROP: length, name offset, value */
			uint32_t len = unit_be32_at(p), nameoff = unit_be32_at(p + 4);
			const char *value = (const char *)p + 8, *name = (const char *)fdt + off_strings + nameoff;

			/*
			 * The Pixel 4a's ABL keeps it in its configuration data: /chosen/cdt/cdb2/bt_addr, the text
			 * "AA:BB:CC:DD:EE:FF" (found by the user in Android's /proc/device-tree)
			 */
			if (in_cdb2 && depth == 4 && starts_with(name, cdb2_name) && name[str_len(cdb2_name)] == 0 && len >= 17) {
				int ok = 1;

				for (int b = 0; b < 6 && ok; b++) {
					int v = 0;

					for (int t = 0; t < 2; t++) {
						int c = value[3 * b + t], d = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' &&
						    (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1;

						ok = ok && d >= 0;
						v = v << 4 | (d & 15);
					}
					ok = ok && (b == 5 || value[3 * b + 2] == ':');
					out[b] = (uint8_t)v;
				}
				if (ok) {
					return 1;
				}
			}
			if (cmdline_key != NULL && in_chosen && depth == 2 && starts_with(name, "bootargs") && name[8] == 0) {
				const char *key = cmdline_key;
				uint32_t key_len = (uint32_t)str_len(key);

				for (uint32_t k = 0; k + key_len + 17 <= len; k++) {
					if ((k == 0 || value[k - 1] == ' ') && starts_with(value + k, key)) {
						const char *a = value + k + key_len;
						int ok = 1;

						for (int b = 0; b < 6 && ok; b++) {
							int hi = a[3 * b], lo = a[3 * b + 1], v = 0;

							for (int t = 0; t < 2; t++) {
								int c = t == 0 ? hi : lo, d = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' &&
								    (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1;

								ok = ok && d >= 0;
								v = v << 4 | (d & 15);
							}
							ok = ok && (b == 5 || a[3 * b + 2] == ':');
							out[b] = (uint8_t)v;
						}
						if (ok) {
							return 1;
						}
					}
				}
			}
			p += 8 + ((len + 3) & ~3u);
		} else if (token == 4) {                /* NOP */
		} else {
			break;                          /* END, or something not understood */
		}
	}
	return 0;
}

/*
 * The colour of the phone's back, in the bootloader's own word for it: the end of a "...color=" option of the command line it
 * gives Android, or a property of that name in its configuration data (both under /chosen of the device tree ABL hands
 * over, as above). Letters, digits, '-' and '_' only; how many were written, 0 when there is none.
 */
static int
abl_color(char *out, uint32_t size)
{
	const uint8_t *fdt = NULL;

	for (uint64_t i = 0; ST->tables != NULL && i < ST->nr_tables && i < 32; i++) {
		const efi_guid *g = &ST->tables[i].guid;

		if (g->a == 0xb1b621d5u && g->b == 0xf19c && g->c == 0x41a5 && g->d[0] == 0x83 && g->d[1] == 0x0b && g->d[7] == 0xe0) {
			fdt = (const uint8_t *)ST->tables[i].table;
		}
	}
	if (fdt == NULL || unit_be32_at(fdt) != 0xd00dfeedu) {
		return 0;
	}
	uint32_t total = unit_be32_at(fdt + 4), off_struct = unit_be32_at(fdt + 8), off_strings = unit_be32_at(fdt + 12);
	const uint8_t *p = fdt + off_struct, *end = fdt + total;
	int depth = 0, in_chosen = 0;

	while (p + 4 <= end) {
		uint32_t token = unit_be32_at(p);

		p += 4;
		if (token == 1) {
			const char *name = (const char *)p;
			uint64_t len = str_len(name);

			if (++depth == 2) {
				in_chosen = len == 6 && starts_with(name, "chosen");
			}
			p += (len + 1 + 3) & ~3ull;
		} else if (token == 2) {
			depth--;
		} else if (token == 3) {
			uint32_t len = unit_be32_at(p), at = len;
			const char *value = (const char *)p + 8, *name = (const char *)fdt + off_strings + unit_be32_at(p + 4);

			if (in_chosen && depth >= 2 && starts_with(name, "bootargs") && name[8] == 0) {
				for (uint32_t k = 0; k + 6 < len && at == len; k++) {
					if (starts_with(value + k, "color=")) {
						at = k + 6;
					}
				}
			} else if (in_chosen && depth >= 2) {
				uint64_t n = str_len(name);

				if (n >= 5 && starts_with(name + n - 5, "color")) {
					at = 0;
				}
			}
			uint32_t n = 0;

			while (at + n < len && n + 1 < size) {
				char c = value[at + n];

				if (!((c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') || c == '-' || c == '_')) {
					break;
				}
				out[n++] = c;
			}
			if (n != 0) {
				out[n] = 0;
				return (int)n;
			}
			p += 8 + ((len + 3) & ~3u);
		} else if (token != 4) {
			break;
		}
	}
	return 0;
}
