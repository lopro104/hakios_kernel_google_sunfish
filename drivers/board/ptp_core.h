/*
 * The camera an iPhone is to a computer (PTP over USB: ISO 15740, and the USB still image class 06/01/01), as far as we
 * have one: it says who it is, opens a session, and has no storage -- what an iPhone says as well while it is locked.
 * The photos are not behind it yet. It is there because of Windows: Apple's driver looks for the multiplexor on the
 * interface after the camera, and Windows' own driver for cameras then talks to this one.
 *
 * Containers, little-endian: length (of all of it), type (1 command, 2 data, 3 response), code, transaction, parameters.
 * One command at a time. No memory, no calls: ptp_take() is given what came in one transfer, and writes what goes back.
 *
 * tests: userland/userland/tests/ptp_test.c
 */
#ifndef _HAKIOS_PTP_CORE_H
#define _HAKIOS_PTP_CORE_H

#define PTP_OUT_MAX     1024u           /* what an answer may take */

struct ptp {
	const char *maker, *name, *serial;
	uint32_t    session;            /* 0: none open */
	uint32_t    skip;               /* bytes of a data phase still to come, which nobody wants */
	uint32_t    waiting;            /* the transaction to be refused after it */
};

static uint32_t
ptp_16(uint8_t *out, uint32_t at, uint32_t v)
{
	out[at] = (uint8_t)v;
	out[at + 1] = (uint8_t)(v >> 8);
	return at + 2;
}

static uint32_t
ptp_32(uint8_t *out, uint32_t at, uint32_t v)
{
	return ptp_16(out, ptp_16(out, at, v & 0xffff), v >> 16);
}

static uint32_t
ptp_get(const uint8_t *in)
{
	return (uint32_t)in[0] | (uint32_t)in[1] << 8 | (uint32_t)in[2] << 16 | (uint32_t)in[3] << 24;
}

/* a string: how many characters with the last 0, and those in UTF-16; none at all is one byte 0 */
static uint32_t
ptp_text(uint8_t *out, uint32_t at, const char *s)
{
	uint32_t n = 0;

	while (n < 63 && s[n] != 0) {
		n++;
	}
	out[at++] = (uint8_t)(n == 0 ? 0 : n + 1);
	for (uint32_t i = 0; i < n; i++) {
		at = ptp_16(out, at, (uint8_t)s[i]);
	}
	return n == 0 ? at : ptp_16(out, at, 0);
}

static uint32_t
ptp_head(uint8_t *out, uint32_t length, uint32_t type, uint32_t code, uint32_t transaction)
{
	return ptp_32(out, ptp_16(out, ptp_16(out, ptp_32(out, 0, length), type), code), transaction);
}

static const uint16_t ptp_operations[] = { 0x1001, 0x1002, 0x1003, 0x1004, 0x1005, 0x1006, 0x1007 };

static uint32_t
ptp_device_info(const struct ptp *p, uint8_t *out, uint32_t at)
{
	const uint32_t n = sizeof(ptp_operations) / sizeof(ptp_operations[0]);

	at = ptp_16(out, at, 100);                      /* the standard's version, 1.00 */
	at = ptp_32(out, at, 0);                        /* nobody's extensions */
	at = ptp_16(out, at, 0);
	at = ptp_text(out, at, "");
	at = ptp_16(out, at, 0);                        /* the standard mode */
	at = ptp_32(out, at, n);
	for (uint32_t i = 0; i < n; i++) {
		at = ptp_16(out, at, ptp_operations[i]);
	}
	at = ptp_32(out, at, 0);                        /* events, properties, formats taken, formats kept: none */
	at = ptp_32(out, at, 0);
	at = ptp_32(out, at, 0);
	at = ptp_32(out, at, 0);
	at = ptp_text(out, at, p->maker);
	at = ptp_text(out, at, p->name);
	at = ptp_text(out, at, "1.0");
	return ptp_text(out, at, p->serial);
}

/*
 * `n' bytes came. The answer is written at `out' (PTP_OUT_MAX): *data bytes of a data container (0: none), and right
 * after them the response, whose length is returned (0: nothing to be said yet). The two are two transfers.
 */
static uint32_t
ptp_take(struct ptp *p, const uint8_t *in, uint32_t n, uint8_t *out, uint32_t *data)
{
	uint32_t length, type, code, transaction, answer = 0x2001 /* well */, at = 12;

	*data = 0;
	if (p->skip != 0) {
		p->skip -= n < p->skip ? n : p->skip;
		return p->skip != 0 ? 0 : ptp_head(out, 12, 3, 0x2005, p->waiting);
	}
	if (n < 12) {
		return 0;
	}
	length = ptp_get(in);
	type = in[4] | (uint32_t)in[5] << 8;
	code = in[6] | (uint32_t)in[7] << 8;
	transaction = ptp_get(in + 8);
	if (type == 2) {                                /* data of a command that was refused already */
		p->skip = length > n ? length - n : 0;
		p->waiting = transaction;
		return p->skip != 0 ? 0 : ptp_head(out, 12, 3, 0x2005, transaction);
	}
	if (type != 1 || length < 12 || length > n) {
		return 0;
	}
	if (p->session == 0 && code != 0x1001 && code != 0x1002) {
		answer = 0x2003;                        /* no session */
	} else {
		switch (code) {
		case 0x1001:
			at = ptp_device_info(p, out, at);
			break;
		case 0x1002:
			if (length < 16 || ptp_get(in + 12) == 0) {
				answer = 0x201d;        /* that parameter is none */
			} else if (p->session != 0) {
				answer = 0x201e;        /* open already */
			} else {
				p->session = ptp_get(in + 12);
			}
			break;
		case 0x1003:
			p->session = 0;
			break;
		case 0x1004:                            /* the storages, and the objects in them: 0 */
		case 0x1007:
			at = ptp_32(out, at, 0);
			break;
		case 0x1005:
			answer = 0x2008;                /* no such storage */
			break;
		case 0x1006:                            /* how many objects: the answer's parameter */
			at = ptp_head(out, 16, 3, answer, transaction);
			return ptp_32(out, at, 0);
		case 0x100c:                            /* these send data first, and are refused after it */
		case 0x100d:
		case 0x1016:
			return 0;
		default:
			answer = 0x2005;                /* not among the operations */
			break;
		}
	}
	if (at != 12) {
		*data = at;
		(void)ptp_head(out, at, 2, code, transaction);
	}
	return ptp_head(out + *data, 12, 3, answer, transaction);
}

#endif
