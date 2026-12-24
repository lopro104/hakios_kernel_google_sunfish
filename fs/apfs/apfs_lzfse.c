/*
 * LZVN and LZFSE, two more of Apple's methods for compressed files (decmpfs types 7 and 8, 11 and 12), and one piece
 * of such a file by any of the methods: what apfs_fs_unpack (apfs_fsw.c) needs. The same file is built into the
 * kernel and into tools/apfs/apfs-wtest.
 *
 * The decoders are Apple's own reference (https://github.com/lzfse/lzfse, commit 88e2d278, BSD 3-clause: lzfse/LICENSE);
 * only their #includes are changed (lzfse/lzfse_port.h).
 */
#include "apfs_lib.h"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-pragmas"
#pragma clang diagnostic ignored "-Wunknown-warning-option"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#pragma clang diagnostic ignored "-Wcast-qual"
#pragma clang diagnostic ignored "-Wcast-align"
#pragma clang diagnostic ignored "-Wmissing-prototypes"
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wimplicit-int-conversion"
#include "lzfse/lzfse_internal.h"
#include "lzfse/lzfse_fse.c"
#include "lzfse/lzvn_decode_base.c"
#include "lzfse/lzfse_decode_base.c"
#pragma clang diagnostic pop

static int
lzvn_piece(const uint8_t *src, size_t len, uint8_t *dst, size_t want, size_t *out)
{
	lzvn_decoder_state s;

	memset(&s, 0, sizeof(s));
	s.src = src;
	s.src_end = src + len;
	s.dst = s.dst_begin = dst;
	s.dst_end = dst + want;
	lzvn_decode(&s);
	*out = (size_t)(s.dst - dst);
	return 0;
}

static int
lzfse_piece(const uint8_t *src, size_t len, uint8_t *dst, size_t want, size_t *out)
{
	lzfse_decoder_state *s = apfs_alloc(sizeof(*s));
	int status;

	if (s == NULL) {
		return ENOMEM;
	}
	s->src = s->src_begin = src;
	s->src_end = src + len;
	s->dst = s->dst_begin = dst;
	s->dst_end = dst + want;
	status = lzfse_decode(s);
	*out = (size_t)(s->dst - dst);
	apfs_free(s, sizeof(*s));
	return status == LZFSE_STATUS_OK || status == LZFSE_STATUS_DST_FULL ? 0 : EINVAL;
}

int
apfs_decmpfs_piece(uint32_t type, const uint8_t *src, size_t len, uint8_t *dst, size_t want)
{
	uint8_t raw;
	size_t out = 0;
	bool fell_back;
	int err;

	/* the first byte of a piece that is stored as it is */
	switch (type) {
	case APFS_DECMPFS_TYPE_RAW_ATTR:
	case APFS_DECMPFS_TYPE_RAW_RSRC:
		raw = 0xcc;
		break;
	case APFS_DECMPFS_TYPE_LZVN_ATTR:
	case APFS_DECMPFS_TYPE_LZVN_RSRC:
		raw = 0x06;     /* (LZVN's end of stream) */
		break;
	default:
		raw = 0xff;
		break;
	}
	if (len == 0) {
		return EINVAL;
	}
	if (src[0] == raw) {
		if (len - 1 != want) {
			return EINVAL;
		}
		memcpy(dst, src + 1, want);
		return 0;
	}
	switch (type) {
	case APFS_DECMPFS_TYPE_ZLIB_ATTR:
	case APFS_DECMPFS_TYPE_ZLIB_RSRC:
	case APFS_DECMPFS_TYPE_LZBITMAP_ATTR:
	case APFS_DECMPFS_TYPE_LZBITMAP_RSRC:
		err = apfs_decode_piece(type, NULL, src, len, dst, want, &out, &fell_back);
		break;
	case APFS_DECMPFS_TYPE_LZVN_ATTR:
	case APFS_DECMPFS_TYPE_LZVN_RSRC:
		err = lzvn_piece(src, len, dst, want, &out);
		break;
	case APFS_DECMPFS_TYPE_LZFSE_ATTR:
	case APFS_DECMPFS_TYPE_LZFSE_RSRC:
		err = lzfse_piece(src, len, dst, want, &out);
		break;
	default:
		return EINVAL;
	}
	if (err == ENOMEM) {
		return err;
	}
	return err != 0 || out != want ? EINVAL : 0;
}
