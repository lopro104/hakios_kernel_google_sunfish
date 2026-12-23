/* SPDX-License-Identifier: APSL-2.0 */
/* drivers/iokit/coachz_bb_ims.h against a modem made up here: the IMS connection from its request to the address told. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "coachz_bb_ims.h"

static struct cbi c;
static struct cbi_msg m;
static uint32_t now = 1000, txn = 7;
static const uint8_t gateway[17] = { 0x20, 1, 0x0d, 0xb8, 0, 1, 0, 2, 0xd0, 0xdc, 0x1f, 1, 2, 0x38, 0xa3, 0x42, 64 };
static const char told6[] = "2001:db8:1:2:d2dc:1fff:fe38:a342";

/* the modem's request to a service of ours, or its answer or indication as a service of its */
static void
modem(uint32_t service, uint32_t flags, uint32_t id, uint32_t message, const uint8_t *tlvs, uint32_t len)
{
	uint8_t *sdu = malloc(7 + len);         /* (of its own size: a read past it is caught) */

	cbd_request(sdu, id, message, len);
	sdu[0] = (uint8_t)flags;
	if (len) {
		memcpy(sdu + 7, tlvs, len);
	}
	cbi_from_modem(&c, service, 3, 0x39, sdu, 7 + len, now);
	free(sdu);
}

static uint32_t
result(uint8_t *t, uint32_t error)
{
	uint8_t v[4] = { error != 0, 0, (uint8_t)error, 0 };

	return cbd_tlv(t, 99, 0x02, v, 4);
}

static uint32_t
message(void)
{
	return cbd_rd16(m.sdu + 3);
}

/* the next message to the modem's WDS, which must be this one */
static void
wds(uint32_t want)
{
	assert(cbi_next(&c, &m) && m.service == CBD_SVC_WDS && message() == want && m.sdu[0] == 0 && cbd_sdu_ok(m.sdu, m.n));
}

static void
answer(uint32_t error, const uint8_t *more, uint32_t len)
{
	uint8_t t[120];
	uint32_t n = result(t, error);

	if (len) {
		memcpy(t + n, more, len);
	}
	modem(CBD_SVC_WDS, 2, cbd_rd16(m.sdu + 1), message(), t, n + len);
}

static void
request(uint32_t sequence, uint32_t instance)
{
	static const uint8_t apn[] = { 3, 'i', 'm', 's', 0, 0, 0, 0, 2, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0xff, 0xff };
	uint8_t t[64];
	uint32_t n = cbd_tlv(t, sizeof(t), 1, apn, sizeof(apn)), len;

	n += cbd_tlv_u32(t + n, sizeof(t) - n, 0x10, sequence);
	n += cbd_tlv_u32(t + n, sizeof(t) - n, 0x12, instance);
	modem(CBI_SVC_DCM, 0, ++txn, 0x20, t, n);
	assert(cbi_next(&c, &m) && m.service == CBI_SVC_DCM && m.sdu[0] == 2 && message() == 0x20 && cbd_rd16(m.sdu + 1) == txn);
	assert(m.node == 3 && m.port == 0x39 && cbd_error(m.sdu, m.n) == 0);
	assert(cbd_u32(m.sdu, m.n, 0x11) == sequence && cbd_u32(m.sdu, m.n, 0x12) == instance);
	assert(*cbd_find(m.sdu, m.n, 0x10, &len) == CBI_HANDLE && len == 1);
}

/* the indication: the address, or NULL: gone */
static void
indication(const char *address, uint32_t family, uint32_t sequence)
{
	uint32_t len = 0;
	const uint8_t *v;

	assert(cbi_next(&c, &m) && m.service == CBI_SVC_DCM && m.sdu[0] == 4 && message() == 0x20 && cbd_sdu_ok(m.sdu, m.n));
	assert(cbd_u32(m.sdu, m.n, 0x10) == sequence);
	v = cbd_find(m.sdu, m.n, 2, &len);
	assert(len == 4 && v[0] == 0 && v[1] == 0 && v[2] == (address ? 0 : 13) && v[3] == 0);
	v = cbd_find(m.sdu, m.n, 0x11, &len);
	assert((v != NULL) == (address != NULL));
	if (address) {
		assert(len == 5 + strlen(address) && cbd_rd32(v) == family && v[4] == strlen(address) && !memcmp(v + 5, address, v[4]));
	}
}

/* RFC 4443's checksum, on its own */
static int
checksum_ok(const uint8_t *p, uint32_t n)
{
	uint32_t sum = 58 + (n - 40);

	for (uint32_t i = 8; i < n; i += 2) {
		sum += (uint32_t)(p[i] << 8 | p[i + 1]);
	}
	while (sum > 0xffff) {
		sum = (sum >> 16) + (sum & 0xffff);
	}
	return sum == 0xffff;
}

static void
to_start(uint32_t family, unsigned profiles)
{
	uint8_t t[32];
	uint32_t len;

	cbi_step(&c, 1, 0, 0, now);
	wds(0xa2);
	assert(*cbd_find(m.sdu, m.n, 0x11, &len) == CBI_MUX && cbd_find(m.sdu, m.n, 0x10, &len)[0] == 4);
	answer(0, NULL, 0);
	wds(0xaf);
	answer(94, NULL, 0);                    /* (it may not know that one) */
	wds(0x4d);
	assert(*cbd_find(m.sdu, m.n, 1, &len) == family);
	answer(0, NULL, 0);
	for (unsigned i = 1; i <= profiles; i++) {
		wds(0x2b);
		assert(cbd_find(m.sdu, m.n, 1, &len)[1] == i && len == 2);
		if (i == 1) {
			answer(0, t, cbd_tlv(t, sizeof(t), 0x14, (const uint8_t *)"internet", 8));
		} else if (i == 3) {
			answer(0, t, cbd_tlv(t, sizeof(t), 0x14, (const uint8_t *)"IMS", 3));
		} else {
			answer(16, NULL, 0);
		}
	}
	wds(0x20);
	assert(*cbd_find(m.sdu, m.n, 0x19, &len) == family);
}

static void
started(uint32_t handle)
{
	uint8_t t[8];

	answer(0, t, cbd_tlv_u32(t, sizeof(t), 1, handle));
}

static void
up6(uint32_t sequence)
{
	uint8_t t[32];
	uint32_t which, n;
	const uint8_t *p;

	wds(0x2d);
	answer(0, t, cbd_tlv(t, sizeof(t), 0x26, gateway, 17));
	for (unsigned i = 0; i < 3; i++) {
		p = cbi_packet_next(&c, &which, &n);
		assert(p && which == i && n == (i == 1 ? 48u : 64u) && p[40] == (i == 1 ? 133 : 135) && checksum_ok(p, n));
		now += CBI_CLAIM_MS;
		cbi_step(&c, 1, 0, 0, now);     /* not told before the address is claimed */
		assert(!cbi_next(&c, &m) && c.state == CBI_CLAIM);
		cbi_packet_sent(&c, which);
	}
	assert(!cbi_packet_next(&c, &which, &n));
	cbi_step(&c, 1, 0, 0, now);
	cbi_step(&c, 1, 0, 0, now);
	indication(told6, 1, sequence);
	assert(c.state == CBI_UP && cbi_next(&c, &m) && m.service == CBI_SVC_IMSA && cbi_next(&c, &m) && m.service == CBI_SVC_IMSA);
	assert(!cbi_next(&c, &m));
}

static void
fresh(void)
{
	cbi_init(&c);
	cbi_step(&c, 1, 0, 0, now);
	assert(!cbi_next(&c, &m) && c.state == CBI_IDLE);       /* nothing before the modem asks */
}

int
main(void)
{
	uint8_t t[120], ns[64] = { 0x60, 0, 0, 0, 0, 24, 58, 255 };
	uint32_t which, n, len;
	const uint8_t *p;

	/* IPv6, the third profile */
	fresh();
	request(0x65, 2);
	cbi_step(&c, 0, 0, 0, now);
	assert(!cbi_next(&c, &m));              /* the data port is not set up */
	to_start(6, 3);
	assert(*cbd_find(m.sdu, m.n, 0x31, &len) == 3 && !cbd_find(m.sdu, m.n, 0x14, &len));
	started(0x1234);
	up6(0x65);
	request(0x66, 2);                       /* asked again while it is up: told again */
	indication(told6, 1, 0x66);

	/* the modem looks for our address: answered; for another: not */
	memcpy(ns + 8, gateway, 16);
	memcpy(ns + 48, c.address, 16);
	ns[40] = 135;
	cbi_packet(&c, ns, 64);
	p = cbi_packet_next(&c, &which, &n);
	assert(p && which == 3 && n == 64 && p[40] == 136 && p[44] == 0x60 && checksum_ok(p, n) && !memcmp(p + 24, gateway, 16) &&
	    !memcmp(p + 8, c.address, 16));
	cbi_packet_sent(&c, which);
	ns[63] ^= 1;
	cbi_packet(&c, ns, 64);
	cbi_packet(&c, ns, 63);
	assert(!cbi_packet_next(&c, &which, &n));

	/* the network ends it: told, and started again later with the same profile */
	n = cbd_tlv(t, sizeof(t), 1, (const uint8_t *)"\1\0", 2);
	modem(CBD_SVC_WDS, 4, 0, 0x22, t, n);
	indication(NULL, 0, 0x66);
	now += CBI_RETRY_MS;
	to_start(6, 0);
	/* the modem lets it go while it starts: the late answer's connection is stopped */
	{
		const struct cbi_msg start = m;

		modem(CBI_SVC_DCM, 0, ++txn, 0x21, t, cbd_tlv_u32(t, sizeof(t), 0x10, 2));
		assert(cbi_next(&c, &m) && m.sdu[0] == 2 && message() == 0x21 && cbd_u32(m.sdu, m.n, 0x11) == 2);
		indication(NULL, 0, 0x66);
		m = start;
		started(0x77);
		wds(0x21);
		assert(cbd_u32(m.sdu, m.n, 1) == 0x77);
	}
	now += 10 * CBI_RETRY_MS;
	cbi_step(&c, 1, 0, 0, now);
	assert(!cbi_next(&c, &m) && c.state == CBI_IDLE);

	/* no profile names it: by its name */
	fresh();
	request(1, 1);
	cbi_step(&c, 1, 0, 0, now);
	for (unsigned i = 0; i < 3; i++) {
		assert(cbi_next(&c, &m));
		answer(0, NULL, 0);
	}
	for (unsigned i = 0; i < CBI_PROFILES; i++) {
		wds(0x2b);
		answer(16, NULL, 0);
	}
	wds(0x20);
	assert((p = cbd_find(m.sdu, m.n, 0x14, &len)) != NULL && len == 3 && !memcmp(p, "ims", 3) && !cbd_find(m.sdu, m.n, 0x31, &len));

	/* IPv4 alone */
	fresh();
	request(1, 1);
	to_start(6, 3);
	answer(14, NULL, 0);
	wds(0x4d);
	assert(*cbd_find(m.sdu, m.n, 1, &len) == 4);
	answer(0, NULL, 0);
	wds(0x20);
	assert(*cbd_find(m.sdu, m.n, 0x19, &len) == 4 && *cbd_find(m.sdu, m.n, 0x31, &len) == 3);
	started(5);
	wds(0x2d);
	answer(0, t, cbd_tlv_u32(t, sizeof(t), 0x1e, 0x0a640107));
	cbi_step(&c, 1, 0, 0, now);
	indication("10.100.1.7", 0, 1);
	assert(!cbi_packet_next(&c, &which, &n));

	/* refused both ways: told, tried again five times and no more */
	fresh();
	request(9, 1);
	for (unsigned i = 0; i < CBI_TRIES; i++) {
		to_start(6, i ? 0 : 3);
		answer(14, NULL, 0);
		wds(0x4d);
		answer(0, NULL, 0);
		wds(0x20);
		answer(14, NULL, 0);
		indication(NULL, 0, 9);
		cbi_step(&c, 1, 0, 0, now);
		assert(!cbi_next(&c, &m));
		now += CBI_RETRY_MS;
	}
	cbi_step(&c, 1, 0, 0, now);
	assert(!cbi_next(&c, &m) && c.refused == 2 * CBI_TRIES && c.start_error == 14);

	/* no answer at all: given up after a minute */
	fresh();
	request(9, 1);
	cbi_step(&c, 1, 0, 0, now);
	wds(0xa2);
	now += CBI_ANSWER_MS;
	cbi_step(&c, 1, 0, 0, now);
	indication(NULL, 0, 9);

	/* the settings and the questions, once; IMSA's words */
	fresh();
	cbi_step(&c, 0, 1, 1, now);
	for (n = 0; cbi_next(&c, &m); n++) {
		assert(cbd_sdu_ok(m.sdu, m.n) && (m.service == CBI_SVC_IMSS || m.service == CBI_SVC_IMSA));
	}
	assert(n == 6);
	cbi_step(&c, 0, 1, 1, now);
	assert(!cbi_next(&c, &m) && c.registered == 0xff && c.set_error == 0xffff);
	n = result(t, 0);
	modem(CBI_SVC_IMSS, 2, 2, 0x8f, t, n);
	assert(c.set_error == 0);
	n = cbd_tlv(t, sizeof(t), 1, (const uint8_t *)"\1", 1);
	n += cbd_tlv_u32(t + n, sizeof(t) - n, 0x11, 2);
	modem(CBI_SVC_IMSA, 4, 0, 0x23, t, n);
	n = result(t, 0);
	n += cbd_tlv_u32(t + n, sizeof(t) - n, 0x11, 2);
	modem(CBI_SVC_IMSA, 2, 9, 0x21, t, n);
	assert(c.registered == 2 && c.voice == 2 && c.sms == 0xff);

	/* the RTP service's request, and one nobody knows */
	n = cbd_tlv_u32(t, sizeof(t), 1, 0x11223344);
	modem(CBI_SVC_RTP, 0, 5, 0x20, t, n);
	assert(cbi_next(&c, &m) && m.service == CBI_SVC_RTP && m.sdu[0] == 2);
	assert(cbi_next(&c, &m) && m.sdu[0] == 4 && cbd_u32(m.sdu, m.n, 0x11) == 0x11223344);
	modem(CBI_SVC_DCM, 0, 5, 0x2e, NULL, 0);
	assert(cbi_next(&c, &m) && m.sdu[0] == 2 && message() == 0x2e && cbd_error(m.sdu, m.n) == 0);

	/* anything at all: no read or write out of place, whatever the state */
	srand(1);
	for (unsigned i = 0; i < 2000000; i++) {
		static const uint32_t services[] = { CBI_SVC_DCM, CBI_SVC_RTP, CBD_SVC_WDS, CBI_SVC_IMSA };
		static const uint8_t messages[] = { 0x20, 0x21, 0x22, 0x2d, 0x4d, 0xa2, 0xaf, 0x2b, 0x23, 0x24 };
		static const uint8_t types[] = { 1, 2, 0x10, 0x11, 0x12, 0x14, 0x1e, 0x25, 0x26 };

		n = rand() % 2 ? result(t, rand() % 3 ? 0 : 14) : 0;
		for (unsigned k = rand() % 4; k; k--) {
			uint8_t v[24];

			for (unsigned b = 0; b < sizeof(v); b++) {
				v[b] = (uint8_t)(rand() % 3 ? rand() % 8 : rand());
			}
			n += cbd_tlv(t + n, sizeof(t) - n, types[rand() % 9], v, rand() % 25);
		}
		modem(services[rand() % 4], (uint32_t)(rand() % 3) * 2, rand() % 2 ? c.wds_txn : (uint32_t)rand() & 0xffff,
		    messages[rand() % 10], t, n);
		now += (uint32_t)(rand() % 400);
		cbi_step(&c, rand() % 8 != 0, rand() % 2, rand() % 2, now);
		while (rand() % 4 && cbi_next(&c, &m)) {
			assert(cbd_sdu_ok(m.sdu, m.n) && m.n <= sizeof(m.sdu));
		}
		if ((p = cbi_packet_next(&c, &which, &n)) != NULL) {
			assert(n <= CBI_PACKET && checksum_ok(p, n));
			if (rand() % 2) {
				cbi_packet_sent(&c, which);
			}
		}
		if (rand() % 5000 == 0) {
			cbi_init(&c);
		}
	}
	printf("bb_ims_test: ok (%u asks and %u connections in the last run of anything)\n", c.asks, c.ups);
	return 0;
}
