/*
 * The phone's end of what a computer's usbmuxd speaks over the cable: the connections in it made to this phone's own
 * servers on 127.0.0.1 (lockdownd's 62078 first of all), and the bytes carried both ways. Nothing is answered here in a
 * server's name. In the kernel (board/sm7150_usb.c) because lockdownd takes a connection only from there: it asks the
 * socket for its peer's process and refuses any -- which keeps programs on the phone away from pairing.
 *
 * The protocol, as usbmuxd's source (libimobiledevice, src/device.c) speaks it from the other end, all big-endian:
 *   packet   protocol, length (of all of it) [, from version 2 on: 0xfeedface, its sequence, the last one seen], payload
 *   0        version: major, minor, 0. The computer asks 2.0, we say 2.0; from then on the long header
 *   1        control: a byte (3, 5, 7: error, warning, words) and text
 *   2        setup: a byte 7; both sequences begin again
 *   6        a TCP header (ports, sequence, acknowledge, flags, window in units of 256) and data. SYN, SYN+ACK, ACK; data
 *            with ACK alone; an end of either kind is a RST. The cable loses nothing: nothing is ever sent twice
 *
 * One caller at a time. Who includes this gives:
 *   mux_socket                                 a type
 *   int  mux_connect(mux_socket *, port)       0: made or being made; else refused
 *   int  mux_connected(mux_socket)             1 yes, 0 not yet, -1 refused
 *   int  mux_send(mux_socket, p, n)            bytes taken, 0 for none now, -1 it is over
 *   int  mux_receive(mux_socket, p, n)         bytes, 0 for none now, -1 it is over
 *   void mux_close(mux_socket)
 *   uint8_t *mux_slot(bool large)              where a packet to the computer is written (large: MUX_PACKET, else 64 bytes),
 *                                              NULL when there is none now; at least two small ones are kept for mux_feed()
 *   void mux_put(uint8_t *slot, uint32_t n)    ... and gone
 *   bool mux_room(void)                        two small slots are free
 *   void *mux_alloc(uint32_t), mux_free(void *, uint32_t)
 *
 * tests: userland/userland/tests/usbmux_test.py, with usbmux_host.c around this file.
 */
#ifndef _HAKIOS_USBMUX_CORE_H
#define _HAKIOS_USBMUX_CORE_H

enum { MUX_VERSION = 0, MUX_CONTROL = 1, MUX_SETUP = 2, MUX_TCP = 6 };
enum { MUX_FIN = 1, MUX_SYN = 2, MUX_RST = 4, MUX_ACK = 16 };
#define MUX_MAGIC       0xfeedfaceu
#define MUX_IN_MAX      65536u          /* the largest the computer sends is 3 * 16384 */
#define MUX_PACKET      16384u          /* the largest of ours: the computer reads that much at a time */
#define MUX_HEADERS     36u
#define MUX_WINDOW      131072u         /* what is held of one connection until its server takes it */
#define MUX_CONNECTIONS 64

struct mux_connection {
	bool       used, opening;
	mux_socket socket;
	uint16_t   theirs, ours;        /* the computer's port and the phone's */
	uint32_t   sent, acked;         /* our sequence, and as far as the computer has it */
	uint32_t   got;                 /* theirs: all up to here is in `hold' or gone to the server */
	uint32_t   window;              /* what the computer takes beyond `acked' */
	uint32_t   told;                /* the window it was last told */
	uint8_t   *hold;
	uint32_t   held, from;
};

static struct {
	struct mux_connection table[MUX_CONNECTIONS];
	unsigned version;
	uint16_t tx_seq, rx_seq;
	uint32_t length;                /* of `in' */
	uint8_t  in[2 * MUX_IN_MAX];
} mux;

static inline uint32_t mux_get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline uint16_t mux_get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline void mux_put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void mux_put32(uint8_t *p, uint32_t v) { mux_put16(p, v >> 16); mux_put16(p + 2, v); }

/* a TCP packet with `length' bytes that are in the slot already (NULL: a small one without any) */
static void
mux_segment(struct mux_connection *c, uint8_t flags, uint8_t *slot, uint32_t length)
{
	if (slot == NULL && (slot = mux_slot(false)) == NULL) {
		return;                 /* (mux_room() was asked before) */
	}
	mux_put32(slot, MUX_TCP);
	mux_put32(slot + 4, MUX_HEADERS + length);
	mux_put32(slot + 8, MUX_MAGIC);
	mux_put16(slot + 12, mux.tx_seq++);
	mux_put16(slot + 14, mux.rx_seq);
	c->told = MUX_WINDOW - c->held;
	mux_put16(slot + 16, c->ours);
	mux_put16(slot + 18, c->theirs);
	mux_put32(slot + 20, c->sent);
	mux_put32(slot + 24, c->got);
	slot[28] = 5 << 4;
	slot[29] = flags;
	mux_put16(slot + 30, c->told >> 8);
	mux_put32(slot + 32, 0);
	mux_put(slot, MUX_HEADERS + length);
	c->sent += length;
}

static void
mux_drop(struct mux_connection *c, bool tell)
{
	if (tell) {
		mux_segment(c, MUX_RST, NULL, 0);
	}
	mux_close(c->socket);
	mux_free(c->hold, MUX_WINDOW);
	bzero(c, sizeof(*c));
}

/* the computer went, or begins anew */
static void
mux_reset(void)
{
	for (int i = 0; i < MUX_CONNECTIONS; i++) {
		if (mux.table[i].used) {
			mux_drop(&mux.table[i], false);
		}
	}
	mux.version = 0;
	mux.tx_seq = 0;
	mux.rx_seq = 0xffff;
	mux.length = 0;
}

static void
mux_refuse(uint16_t ours, uint16_t theirs, uint32_t got)
{
	struct mux_connection none = { .ours = ours, .theirs = theirs, .got = got };

	mux_segment(&none, MUX_RST | MUX_ACK, NULL, 0);
}

static void
mux_open(uint16_t ours, uint16_t theirs, uint32_t sequence, uint32_t window)
{
	struct mux_connection *c = NULL;
	uint8_t *hold;
	mux_socket s;

	for (int i = 0; i < MUX_CONNECTIONS && c == NULL; i++) {
		c = mux.table[i].used ? NULL : &mux.table[i];
	}
	if (c == NULL || (hold = mux_alloc(MUX_WINDOW)) == NULL) {
		mux_refuse(ours, theirs, sequence + 1);
		return;
	}
	if (mux_connect(&s, ours) != 0) {
		mux_free(hold, MUX_WINDOW);
		mux_refuse(ours, theirs, sequence + 1);
		return;
	}
	*c = (struct mux_connection){ .used = true, .opening = true, .socket = s, .ours = ours, .theirs = theirs,
	                              .got = sequence + 1, .window = window, .hold = hold };
}

/* what is held goes to the server, as much as it takes */
static bool
mux_pour(struct mux_connection *c)
{
	while (c->held != 0) {
		const int n = mux_send(c->socket, c->hold + c->from, c->held);

		if (n < 0) {
			return false;
		}
		if (n == 0) {
			return true;
		}
		c->from += (uint32_t)n;
		c->held -= (uint32_t)n;
	}
	c->from = 0;
	return true;
}

static void
mux_tcp(const uint8_t *p, uint32_t length)
{
	const uint32_t head = length >= 20 ? (uint32_t)(p[12] >> 4) * 4 : 0;
	struct mux_connection *c = NULL;
	uint32_t sequence, acked, window;
	uint16_t theirs, ours;
	uint8_t flags;

	if (head < 20 || head > length) {
		return;
	}
	theirs = mux_get16(p);
	ours = mux_get16(p + 2);
	sequence = mux_get32(p + 4);
	acked = mux_get32(p + 8);
	flags = p[13];
	window = (uint32_t)mux_get16(p + 14) << 8;
	p += head;
	length -= head;
	for (int i = 0; i < MUX_CONNECTIONS && c == NULL; i++) {
		c = mux.table[i].used && mux.table[i].theirs == theirs && mux.table[i].ours == ours ? &mux.table[i] : NULL;
	}
	if (flags & MUX_RST) {
		if (c != NULL) {
			mux_drop(c, false);
		}
		return;
	}
	if (flags == MUX_SYN) {
		if (c != NULL) {
			mux_drop(c, false);
		}
		mux_open(ours, theirs, sequence, window);
		return;
	}
	if (c == NULL) {
		mux_refuse(ours, theirs, sequence + length);
		return;
	}
	/* (never on a cable that loses nothing, from a computer that keeps to the window and has not more than it was sent) */
	if (c->opening || c->sent - acked > c->sent - c->acked ||
	    (length != 0 && (sequence != c->got || length > MUX_WINDOW - c->held))) {
		mux_drop(c, true);
		return;
	}
	c->acked = acked;
	c->window = window;
	if (length != 0) {
		if (c->from + c->held + length > MUX_WINDOW) {
			memmove(c->hold, c->hold + c->from, c->held);
			c->from = 0;
		}
		memcpy(c->hold + c->from + c->held, p, length);
		c->held += length;
		c->got += length;
		if (!mux_pour(c)) {
			mux_drop(c, true);
			return;
		}
		mux_segment(c, MUX_ACK, NULL, 0);
	}
	if (flags & MUX_FIN) {
		mux_drop(c, false);
	}
}

static void
mux_take(const uint8_t *p, uint32_t length)
{
	const uint32_t protocol = mux_get32(p);

	if (protocol == MUX_VERSION && length >= 20) {
		uint8_t *slot;

		mux_reset();
		if ((slot = mux_slot(false)) != NULL) {
			bzero(slot, 20);
			mux_put32(slot + 4, 20);
			mux_put32(slot + 8, 2);
			mux_put(slot, 20);
			mux.version = 2;
		}
		return;
	}
	if (length < 16 || mux.version < 2) {
		return;
	}
	mux.rx_seq = mux_get16(p + 12);
	if (protocol == MUX_SETUP) {
		mux.tx_seq = 0;
	} else if (protocol == MUX_TCP) {
		mux_tcp(p + 16, length - 16);
	}
}

/*
 * `more' bytes from the computer (put behind the ones there): how many were taken. Fewer than all: again when mux_room()
 * says so.
 */
static uint32_t
mux_feed(const uint8_t *p, uint32_t more)
{
	const uint32_t n = MIN(more, (uint32_t)sizeof(mux.in) - mux.length);
	uint32_t at = 0;

	memcpy(mux.in + mux.length, p, n);
	mux.length += n;
	while (mux.length - at >= 8 && mux_room()) {
		const uint32_t length = mux_get32(mux.in + at + 4);

		if (length < 8 || length > MUX_IN_MAX) {
			at = mux.length;        /* not a packet: all that came is thrown away */
			break;
		}
		if (mux.length - at < length) {
			break;
		}
		if (mux_get32(mux.in + at) == MUX_VERSION) {
			const uint32_t all = mux.length;

			mux_take(mux.in + at, length);  /* (everything begins anew, but what came behind it counts) */
			mux.length = all;
		} else {
			mux_take(mux.in + at, length);
		}
		at += length;
	}
	memmove(mux.in, mux.in + at, mux.length - at);
	mux.length -= at;
	return n;
}

/* the servers' side: what they say and what they have room for. True: something was done, and more may be */
static bool
mux_serve(void)
{
	bool done = false;

	for (int i = 0; i < MUX_CONNECTIONS; i++) {
		struct mux_connection *c = &mux.table[i];
		uint32_t want, under_way;
		uint8_t *slot;
		int n;

		if (!c->used || !mux_room()) {
			continue;
		}
		if (c->opening) {
			n = mux_connected(c->socket);
			if (n < 0) {
				mux_drop(c, true);
			} else if (n > 0) {
				c->opening = false;
				mux_segment(c, MUX_SYN | MUX_ACK, NULL, 0);
				c->sent++;
				c->acked = c->sent - 1;
			}
			done = done || n != 0;
			continue;
		}
		if (c->held != 0) {
			if (!mux_pour(c)) {
				mux_drop(c, true);
				done = true;
				continue;
			}
			if (MUX_WINDOW - c->held >= c->told + MUX_WINDOW / 4) {
				mux_segment(c, MUX_ACK, NULL, 0);
				if (!mux_room()) {
					continue;
				}
			}
		} else if (c->told < MUX_WINDOW * 3 / 4) {
			mux_segment(c, MUX_ACK, NULL, 0);
			if (!mux_room()) {
				continue;
			}
		}
		under_way = c->sent - c->acked;
		want = c->window > under_way ? c->window - under_way : 0;
		if (want == 0 || (slot = mux_slot(true)) == NULL) {
			continue;
		}
		n = mux_receive(c->socket, slot + MUX_HEADERS, MIN(want, MUX_PACKET - MUX_HEADERS));
		if (n > 0) {
			mux_segment(c, MUX_ACK, slot, (uint32_t)n);
			done = true;
		} else {
			mux_put(slot, 0);       /* (given back) */
			if (n < 0) {
				mux_drop(c, true);
				done = true;
			}
		}
	}
	return done;
}

#endif /* _HAKIOS_USBMUX_CORE_H */
