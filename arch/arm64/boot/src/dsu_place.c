/* Part of the loader (included by loader.c, not compiled alone): the DSU image found on the phone, and read through its extents. */
/*
 * boot-arg dsu_bytes=N (run.c): of several different copies of the metadata, the one whose system_gsi is N bytes. The
 * metadata partition keeps the copies of earlier installs in blocks nothing has written over since (a DSU installed again,
 * 2026-11-23: the old 4292063232-byte copy beside the new 4366548992-byte one), and without a way to tell them apart the
 * loader had chosen none and served no "dsu".
 */
static uint64_t dsu_bytes_wanted;
#define DSU_COPIES 8
/* where the copies of the chosen system_gsi's metadata are: userdata_gsi is taken from the same ones */
static uint64_t dsu_chosen_at[DSU_COPIES];
static unsigned dsu_chosen_ats;

struct dsu_copy {
	uint64_t at[DSU_COPIES], bytes, sum;
	unsigned ats, n;
};

static uint64_t
dsu_sum(const struct dsu_ext *e, unsigned n)
{
	uint64_t s = n;

	for (unsigned i = 0; i < n; i++) {
		s = s * 1000003u ^ (e[i].sector * 31u + e[i].count);
	}
	return s;
}

/* the copy at metadata offset AT read and parsed again, into OUT */
static int
dsu_parse_at(efi_block_io *meta, efi_block_io *data, uint64_t at, const char *want, struct dsu_ext *out, unsigned *out_n,
    uint64_t *out_bytes)
{
	uint64_t bs = meta->media->block_size, meta_bytes = (meta->media->last_block + 1) * bs, n = sizeof(ufs_buffer);

	if (at >= meta_bytes || at % bs) {
		return 0;
	}
	n = meta_bytes - at < n ? meta_bytes - at : n;
	n -= n % bs;
	if (EFI_ERROR(meta->read_blocks(meta, meta->media->media_id, at / bs, n, ufs_buffer))) {
		return 0;
	}
	return dsu_parse(ufs_buffer, n, (data->media->last_block + 1) * data->media->block_size / 512, want, out, out_n, out_bytes);
}

static efi_status dsu_io(const struct dsu_ext *ext, unsigned n_ext, uint64_t image_bytes, efi_block_io *data, uint64_t offset,
    uint64_t n, uint8_t *dest, int write);

/* whether a system image of BYTES through these extents begins with an APFS container of its size (NXSB, block size x count) */
static int
dsu_is_apfs(const struct dsu_ext *e, unsigned n, uint64_t bytes, efi_block_io *data)
{
	uint64_t size;

	if (EFI_ERROR(dsu_io(e, n, bytes, data, 0, 4096, ufs_buffer, 0)) || *(const uint32_t *)(ufs_buffer + 32) != 0x4253584eu) {
		return 0;
	}
	size = (uint64_t)*(const uint32_t *)(ufs_buffer + 36) * *(const uint64_t *)(ufs_buffer + 40);
	return size <= bytes && size + (1u << 20) > bytes;
}

/*
 * Find the extents of the DSU partition WANT (into OUT, *OUT_N, *OUT_BYTES). Every copy of the metadata naming it is
 * gathered (the same table may be there more than once); of different ones: the one dsu_bytes= names; else, for the system
 * image, the one through whose extents an APFS container of its size begins; for userdata_gsi, the one in the same copies as
 * the system image chosen. 1 when one is chosen.
 */
static int
dsu_find_named(const char *want, struct dsu_ext *out, unsigned *out_n, uint64_t *out_bytes, efi_block_io **userdata_out)
{
	efi_block_io *meta = partition_named("metadata"), *data = partition_named("userdata");
	uint64_t bs, meta_bytes, chunk = sizeof(ufs_buffer);
	static struct dsu_copy copies[DSU_COPIES];
	unsigned kinds = 0, chosen = DSU_COPIES;
	int system = want[0] == 's';

	if (meta == NULL || data == NULL) {
		print("dsu: no %s partition\n", meta == NULL ? "metadata" : "userdata");
		return 0;
	}
	bs = meta->media->block_size;
	meta_bytes = (meta->media->last_block + 1) * bs;
	for (uint64_t at = 0; at < meta_bytes; at += chunk - 64 * 1024) {
		uint64_t n = meta_bytes - at < chunk ? meta_bytes - at : chunk;

		n -= n % bs;
		if (EFI_ERROR(meta->read_blocks(meta, meta->media->media_id, at / bs, n, ufs_buffer))) {
			print("dsu: metadata read failed at %x\n", at);
			return 0;
		}
		/* only blocks in the first part of the window start a copy: the last 64 KB are read again next time */
		for (uint64_t b = 0; b + 4096 <= n && (b < chunk - 64 * 1024 || at + n == meta_bytes); b += 4096) {
			uint64_t sum;
			unsigned k;

			if (*(const uint32_t *)(ufs_buffer + b) != LP_GEOMETRY_MAGIC ||
			    !dsu_parse(ufs_buffer + b, n - b, (data->media->last_block + 1) * data->media->block_size / 512, want, out, out_n, out_bytes)) {
				continue;
			}
			print("dsu: lp_metadata at %x of metadata: %s %d bytes in %d extents, the first at sector %x\n",
			    at + b, want, *out_bytes, (uint64_t)*out_n, out[0].sector);
			sum = dsu_sum(out, *out_n);
			for (k = 0; k < kinds && !(copies[k].bytes == *out_bytes && copies[k].n == *out_n && copies[k].sum == sum); k++) {
			}
			if (k == kinds) {
				if (kinds == DSU_COPIES) {
					continue;
				}
				copies[kinds].bytes = *out_bytes, copies[kinds].n = *out_n, copies[kinds].sum = sum, copies[kinds].ats = 0;
				kinds++;
			}
			if (copies[k].ats < DSU_COPIES) {
				copies[k].at[copies[k].ats++] = at + b;
			}
		}
	}
	if (kinds == 0) {
		print("dsu: no lp_metadata with a %s in the metadata partition\n", want);
		return 0;
	}
	if (kinds == 1) {
		chosen = 0;
	}
	for (unsigned k = 0; k < kinds && chosen == DSU_COPIES && system && dsu_bytes_wanted != 0; k++) {
		if (copies[k].bytes == dsu_bytes_wanted) {
			chosen = k;
			print("dsu: %d different copies: the one of %d bytes (dsu_bytes=)\n", (uint64_t)kinds, dsu_bytes_wanted);
		}
	}
	for (unsigned k = 0; k < kinds && chosen == DSU_COPIES && !system; k++) {
		for (unsigned a = 0; a < copies[k].ats && chosen == DSU_COPIES; a++) {
			for (unsigned c = 0; c < dsu_chosen_ats; c++) {
				if (copies[k].at[a] == dsu_chosen_at[c]) {
					chosen = k;
					print("dsu: %d different copies of %s: the one beside the system image's, at %x\n", (uint64_t)kinds, want,
					    copies[k].at[a]);
					break;
				}
			}
		}
	}
	if (chosen == DSU_COPIES && system) {
		unsigned apfs = 0;

		for (unsigned k = 0; k < kinds; k++) {
			if (dsu_parse_at(meta, data, copies[k].at[0], want, out, out_n, out_bytes) && dsu_is_apfs(out, *out_n, *out_bytes, data)) {
				print("dsu: the copy of %d bytes leads to an APFS container of its size\n", copies[k].bytes);
				chosen = apfs++ == 0 ? k : DSU_COPIES + 1;
			}
		}
		if (apfs != 1) {
			chosen = DSU_COPIES;
		}
	}
	if (chosen >= DSU_COPIES) {
		print("dsu: two different copies of the metadata (%d in all) name %s, and nothing says which: none chosen (dsu_bytes=N "
		    "picks one)\n", (uint64_t)kinds, want);
		return 0;
	}
	if (!dsu_parse_at(meta, data, copies[chosen].at[0], want, out, out_n, out_bytes)) {
		print("dsu: the chosen copy of %s could not be read again\n", want);
		return 0;
	}
	if (system) {
		dsu_chosen_ats = copies[chosen].ats;
		memcpy(dsu_chosen_at, copies[chosen].at, sizeof(dsu_chosen_at));
	}
	*userdata_out = data;
	return 1;
}

/* system_gsi: the Darwin system volume */
static int
dsu_find(efi_block_io **userdata_out)
{
	return dsu_find_named("system_gsi", dsu_extent, &dsu_extents, &dsu_bytes, userdata_out);
}

/* userdata_gsi: the DSU's data image (none unless the install made one) */
static int
dsud_find(efi_block_io **userdata_out)
{
	return dsu_find_named("userdata_gsi", dsud_extent, &dsud_extents, &dsud_bytes, userdata_out);
}

/*
 * `n` bytes of a DSU image (its extents EXT, N_EXT of them, IMAGE_BYTES in all) from byte `offset` (both whole
 * blocks), through its extents: read into DEST, or with WRITE set written from it.
 */
static efi_status
dsu_io(const struct dsu_ext *ext, unsigned n_ext, uint64_t image_bytes, efi_block_io *data, uint64_t offset, uint64_t n,
    uint8_t *dest, int write)
{
	uint64_t bs = data->media->block_size, image_at = 0;

	if (offset > image_bytes || n > image_bytes - offset || offset % bs || n % bs) {
		return 0x8000000000000002ULL;   /* EFI_INVALID_PARAMETER */
	}
	for (unsigned x = 0; x < n_ext && n > 0; x++) {
		uint64_t len = ext[x].count * 512;

		while (n > 0 && offset < image_at + len) {
			uint64_t at = ext[x].sector * 512 + (offset - image_at), piece = image_at + len - offset;
			efi_status st;

			if (piece > n) {
				piece = n;
			}
			if (at % bs) {
				return 0x8000000000000002ULL;
			}
			st = write ? data->write_blocks(data, data->media->media_id, at / bs, piece, dest)
			    : data->read_blocks(data, data->media->media_id, at / bs, piece, dest);
			if (EFI_ERROR(st)) {
				return st;
			}
			dest += piece;
			offset += piece;
			n -= piece;
		}
		image_at += len;
	}
	return n == 0 ? 0 : 0x8000000000000002ULL;
}

static efi_status
dsu_read(efi_block_io *data, uint64_t offset, uint64_t n, uint8_t *dest)
{
	return dsu_io(dsu_extent, dsu_extents, dsu_bytes, data, offset, n, dest, 0);
}
