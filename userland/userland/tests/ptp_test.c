/* drivers/board/ptp_core.h, spoken to as a computer's camera driver does. cc -I drivers/board ptp_test.c && ./a.out */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ptp_core.h"

static struct ptp p = { .maker = "Maker", .name = "Phone", .serial = "0123" };
static uint8_t out[PTP_OUT_MAX + 16];
static uint32_t data, n;

static void
ask(uint32_t code, uint32_t transaction, int parameters, uint32_t one)
{
	uint8_t in[16];

	(void)ptp_32(in, ptp_head(in, 12 + 4 * (uint32_t)parameters, 1, code, transaction), one);
	memset(out, 0xee, sizeof(out));
	n = ptp_take(&p, in, 12 + 4 * (uint32_t)parameters, out, &data);
	for (uint32_t i = data + n; i < sizeof(out); i++) {
		assert(out[i] == 0xee);
	}
}

static uint32_t
answered(uint32_t transaction)
{
	const uint8_t *r = out + data;

	assert(n >= 12 && ptp_get(r) == n && r[4] == 3 && ptp_get(r + 8) == transaction);
	assert(data == 0 || (ptp_get(out) == data && out[4] == 2 && ptp_get(out + 8) == transaction));
	return r[6] | (uint32_t)r[7] << 8;
}

int
main(void)
{
	uint8_t big[600] = { 0 };

	ask(0x1004, 0, 0, 0); assert(answered(0) == 0x2003 && data == 0);
	ask(0x1001, 0, 0, 0); assert(answered(0) == 0x2001 && data > 60);
	assert(out[12] == 100 && out[12 + 8] == 0 && ptp_get(out + 12 + 11) == 7);
	assert(out[12 + 15] == 0x01 && out[12 + 16] == 0x10);
	{	/* the four strings end where the data does */
		uint32_t at = 12 + 15 + 14 + 16;
		const char *want[4] = { "Maker", "Phone", "1.0", "0123" };

		for (int i = 0; i < 4; i++) {
			assert(out[at] == strlen(want[i]) + 1);
			for (size_t j = 0; j <= strlen(want[i]); j++) {
				assert(out[at + 1 + 2 * j] == (uint8_t)want[i][j] && out[at + 2 + 2 * j] == 0);
			}
			at += 1 + 2 * out[at];
		}
		assert(at == data);
	}
	ask(0x1002, 0, 1, 0); assert(answered(0) == 0x201d);
	ask(0x1002, 0, 1, 7); assert(answered(0) == 0x2001 && p.session == 7);
	ask(0x1002, 1, 1, 8); assert(answered(1) == 0x201e && p.session == 7);
	ask(0x1004, 2, 0, 0); assert(answered(2) == 0x2001 && data == 16 && ptp_get(out + 12) == 0);
	ask(0x1005, 3, 1, 0x10001); assert(answered(3) == 0x2008 && data == 0);
	ask(0x1006, 4, 1, 0xffffffff); assert(answered(4) == 0x2001 && n == 16 && ptp_get(out + 12) == 0);
	ask(0x1007, 5, 1, 0xffffffff); assert(answered(5) == 0x2001 && data == 16);
	ask(0x9801, 6, 0, 0); assert(answered(6) == 0x2005);
	/* a command with data: refused when all of that is here */
	ask(0x100c, 7, 0, 0); assert(n == 0 && data == 0);
	(void)ptp_head(big, 1000, 2, 0x100c, 7);
	assert(ptp_take(&p, big, 600, out, &data) == 0);
	n = ptp_take(&p, big, 400, out, &data); assert(answered(7) == 0x2005 && p.skip == 0);
	/* nonsense: nothing, and the next one is answered */
	for (uint32_t i = 0; i < 12; i++) {
		assert(ptp_take(&p, big, i, out, &data) == 0);
	}
	(void)ptp_head(big, 5000, 1, 0x1001, 8); assert(ptp_take(&p, big, 600, out, &data) == 0);
	ask(0x1003, 9, 0, 0); assert(answered(9) == 0x2001 && p.session == 0);
	/* the longest names there can be */
	p.maker = p.name = p.serial = "0123456789012345678901234567890123456789012345678901234567890123456789";
	ask(0x1001, 10, 0, 0); assert(answered(10) == 0x2001 && data + n < PTP_OUT_MAX);
	puts("ptp: ok");
	return 0;
}
