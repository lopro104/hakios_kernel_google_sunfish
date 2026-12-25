/*
 * The size of an HEVC stream's coded pictures, from its sequence parameter set (Rec. ITU-T H.265 7.3.2.2, 7.3.3): a multiple of its
 * smallest coding block, at least the size it is shown at. 1920x1080 may be coded as 1920x1088 with the rest cropped.
 */
#ifndef HAKIOS_HEVC_SIZE_H
#define HAKIOS_HEVC_SIZE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct hevc_bits { const uint8_t *p; size_t len, at; bool short_of; };

/* (at: in bits of the bytes that are left once the 3 of every 0 0 3 is taken out, hevc_coded_size()) */
static uint32_t
hevc_take(struct hevc_bits *b, unsigned n)
{
	uint32_t v = 0;

	while (n-- > 0) {
		if (b->at / 8 >= b->len) {
			b->short_of = true;
			return 0;
		}
		v = v << 1 | (b->p[b->at / 8] >> (7 - b->at % 8) & 1);
		b->at++;
	}
	return v;
}

static uint32_t
hevc_ue(struct hevc_bits *b)
{
	unsigned zeros = 0;

	while (!b->short_of && hevc_take(b, 1) == 0) {
		if (++zeros == 32) {
			b->short_of = true;
		}
	}
	return b->short_of ? 0 : (1u << zeros) - 1 + hevc_take(b, zeros);
}

/* `sps': the whole unit, its two header bytes too. False, and nothing written, when it cannot be read. */
static bool
hevc_coded_size(const uint8_t *sps, size_t len, uint32_t *width, uint32_t *height)
{
	uint8_t raw[256];
	struct hevc_bits b = { raw, 0, 0, false };
	unsigned layers, zeros = 0, w, h, profile = 0, level = 0;

	for (size_t i = 2; i < len && b.len < sizeof(raw); i++) {
		if (zeros >= 2 && sps[i] == 3) {
			zeros = 0;
			continue;
		}
		zeros = sps[i] == 0 ? zeros + 1 : 0;
		raw[b.len++] = sps[i];
	}
	if (len < 3 || (sps[0] >> 1 & 0x3f) != 33) {
		return false;
	}
	(void)hevc_take(&b, 4);                 /* the video parameter set's id */
	layers = hevc_take(&b, 3);
	(void)hevc_take(&b, 1);
	b.at += 96;                             /* the general profile (88) and level (8) */
	for (unsigned i = 0; i < layers; i++) {
		profile |= hevc_take(&b, 1) << i;
		level |= hevc_take(&b, 1) << i;
	}
	if (layers > 0) {
		b.at += 2 * (8 - layers);
	}
	for (unsigned i = 0; i < layers; i++) {
		b.at += (profile >> i & 1 ? 88 : 0) + (level >> i & 1 ? 8 : 0);
	}
	(void)hevc_ue(&b);                      /* its own id */
	if (hevc_ue(&b) == 3) {                 /* the chroma format */
		(void)hevc_take(&b, 1);
	}
	w = hevc_ue(&b);
	h = hevc_ue(&b);
	if (b.short_of || w == 0 || h == 0 || w > 16384 || h > 16384) {
		return false;
	}
	*width = w;
	*height = h;
	return true;
}

#endif /* HAKIOS_HEVC_SIZE_H */
