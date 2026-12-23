/* An access point's frames (drivers/board/wlan_ap_frames.h): ours are well formed, and nothing a stranger sends is read past its end. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../drivers/board/wlan_ap_frames.h"

static struct ap_config
config(uint16_t mhz)
{
	struct ap_config c = { .mac = { 2, 0, 0, 0, 0, 1 }, .ssid_len = 11, .channel = 6, .rsn = true, .mhz = mhz };

	memcpy(c.ssid, "hakios-test", 11);
	return c;
}

/* every element whole up to the last byte */
static void
well_formed(const uint8_t *f, uint32_t n, uint32_t head)
{
	uint32_t o = head;

	assert(n > head);
	while (o + 2 <= n && o + 2 + f[o + 1] <= n) {
		o += 2u + f[o + 1];
	}
	assert(o == n);
}

/* the exact length on the heap, so that one byte too far is caught */
static void
feed(const struct ap_config *c, const uint8_t *f, size_t n)
{
	uint8_t *copy = malloc(n ? n : 1), eth[1600], answer[AP_FRAME_MAX];
	struct ap_client cl;
	size_t e;

	memcpy(copy, f, n);
	(void)ap_probe_is_ours(c, copy, n);
	if (ap_read_request(c, copy, n, &cl)) {
		assert(cl.nrates > 0 && cl.nrates <= 16 && cl.ie_len <= sizeof(cl.ie));
		assert(ap_assoc_response(c, answer, sizeof(answer), &cl, 1, 0) != 0);
	}
	e = ap_to_ethernet(copy, n, c->mac, eth, sizeof(eth));
	assert(e == 0 || (e >= 14 && e <= sizeof(eth)));
	free(copy);
}

int
main(void)
{
	static const uint8_t all[6] = { 255, 255, 255, 255, 255, 255 };
	static const uint8_t request[] = {
		0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 4, 0, 0, 0, 0, 9, 2, 0, 0, 0, 0, 1, 0, 0, 0x31, 4, 10, 0,
		0, 11, 'h', 'a', 'k', 'i', 'o', 's', '-', 't', 'e', 's', 't', 1, 9, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24, 0xff,
		48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0,
		45, 26, 0x6f, 0, 3, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
		221, 7, 0, 0x50, 0xf2, 2, 0, 1, 0
	};
	uint8_t f[AP_FRAME_MAX], data[64] = { 0x08, 1 }, eth[64];
	struct ap_config c = config(2437);
	struct ap_client cl;
	uint32_t n, tim = 0;

	for (unsigned k = 0; k < 4; k++) {
		c = config(k & 1 ? 5180 : 2437);
		c.hidden = k & 2;
		n = ap_beacon(&c, f, sizeof(f), true, all, &tim);
		well_formed(f, n, 36);
		assert(f[tim] == 5 && ap_find_ie(f + 36, n - 36, 48) != NULL && ap_find_ie(f + 36, n - 36, 0)[1] == (c.hidden ? 0 : 11));
		n = ap_beacon(&c, f, sizeof(f), false, all, NULL);
		well_formed(f, n, 36);
		assert(ap_find_ie(f + 36, n - 36, 0)[1] == 11 && ap_find_ie(f + 36, n - 36, 5) == NULL);
		assert(ap_beacon(&c, f, 60, true, all, NULL) == 0);
	}
	/* iOS's own elements: whole or not at all, and no second RSN */
	c = config(2437);
	c.extra[0] = 221; c.extra[1] = 10; c.extra[12] = 48; c.extra[13] = 2; c.extra[16] = 221; c.extra[17] = 200; c.extra_len = 100;
	n = ap_beacon(&c, f, sizeof(f), true, all, NULL);
	well_formed(f, n, 36);

	c = config(2437);
	assert(ap_read_request(&c, request, sizeof(request), &cl));
	assert(cl.nrates == 8 && cl.wmm && cl.ht && cl.ht_caps == 0x6f && cl.ie_len == 22 && cl.ie[0] == 48 && cl.mac[5] == 9);
	n = ap_assoc_response(&c, f, sizeof(f), &cl, 1, 0);
	well_formed(f, n, 30);
	assert(f[0] == AP_FC_ASSOC_RESP && f[28] == 1 && f[29] == 0xc0);
	c.ssid[0] = 'x';
	assert(!ap_read_request(&c, request, sizeof(request), &cl));
	c = config(2437);

	memcpy(data + 4, c.mac, 6); data[10] = 4; data[16] = 6;
	memcpy(data + 24, "\xaa\xaa\x03\0\0\0\x08\0", 8);
	assert(ap_to_ethernet(data, 60, c.mac, eth, sizeof(eth)) == 42 && eth[0] == 6 && eth[6] == 4 && eth[12] == 8);
	assert(ap_to_ethernet(data, 60, c.mac, eth, 41) == 0);

	for (size_t cut = 0; cut <= sizeof(request); cut++) {
		feed(&c, request, cut);
	}
	srand(1);
	for (unsigned k = 0; k < 400000; k++) {
		uint8_t g[AP_FRAME_MAX];
		size_t len = k & 1 ? sizeof(request) : (size_t)rand() % sizeof(g);

		if (k & 1) {
			memcpy(g, request, sizeof(request));
			for (int i = rand() % 6; i >= 0; i--) {
				g[(size_t)rand() % sizeof(request)] = (uint8_t)rand();
			}
		} else {
			for (size_t i = 0; i < len; i++) {
				g[i] = (uint8_t)rand();
			}
		}
		feed(&c, g, len);
	}
	printf("wlan_ap_frames_test: ok\n");
	return 0;
}
