/*
 * What wakes the sleeping system of what the modem sends (drivers/board/sm7150_mpss.c glink_wants_the_system()): the
 * function itself, cut out of the driver by run.sh between its two marks into glink_asleep.inc, over a queue made here.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>

#define MIN(a, b)       ((a) < (b) ? (a) : (b))
#include "glink_asleep.inc"

static uint8_t fifo[512];
static uint32_t descs[4];
static int failures;

/* a message at the queue's head, as the modem puts it there: around its end, rounded up to 8 bytes */
static void
put(const void *data, uint32_t len)
{
	uint8_t whole[256] = { 0 };

	memcpy(whole, data, len);
	for (uint32_t i = 0; i < ((len + 7) & ~7u); i++) {
		fifo[descs[3]] = whole[i];
		descs[3] = (descs[3] + 1) % sizeof(fifo);
	}
}

static void
data(uint32_t port, uint32_t qtype, uint8_t type, uint16_t message, uint32_t body)
{
	struct { struct glink_msg_tx_data t; struct qrtr_hdr_v1 q; uint8_t qmi[64]; } __attribute__((packed)) p;

	memset(&p, 0, sizeof(p));
	p.t.cmd = GLINK_CMD_TX_DATA;
	p.t.chunk_size = (uint32_t)sizeof(p.q) + body;
	p.q.type = qtype;
	p.q.src_port_id = port;
	p.qmi[0] = type;
	p.qmi[3] = (uint8_t)message;
	p.qmi[4] = (uint8_t)(message >> 8);
	put(&p, (uint32_t)(sizeof(p.t) + sizeof(p.q)) + body);
}

static void
start(uint32_t at)
{
	memset(fifo, 0xee, sizeof(fifo));
	descs[2] = descs[3] = at;
}

static void
check(const char *what, bool expected)
{
	uint32_t tail = descs[2];
	bool got = glink_wants_the_system();

	if (got != expected || descs[2] != tail) {
		failures++;
		fprintf(stderr, "FAIL: %s: %s\n", what, got ? "wakes" : "does not wake");
	}
}

int
main(void)
{
	g_glink.descs = descs;
	g_glink.rx_fifo = fifo;
	g_glink.rx_size = sizeof(fifo);
	check("no link yet", false);
	g_glink.ready = true;
	/* every place in the queue, so that each message lies around its end once */
	for (uint32_t at = 0; at < sizeof(fifo); at += 8) {
		start(at);
		check("nothing", false);
		data(3, QRTR_TYPE_DATA, 4, 0x24, 20);
		check("a network indication", false);
		data(5, QRTR_TYPE_DATA, 2, 0x22, 16);
		check("an answer", false);
		struct glink_msg done = { GLINK_CMD_RX_DONE_W_REUSE, 1, 7 };
		put(&done, sizeof(done));
		uint32_t intents[6] = { GLINK_CMD_INTENT, 2, 64, 1, 64, 2 };
		put(intents, sizeof(intents));
		check("bookkeeping", false);
		data(9, QRTR_TYPE_DATA, 4, 0x2e, 30);
		check("a call behind all that", true);
		start(at);
		data(5, QRTR_TYPE_DATA, 4, 0x01, 40);
		check("a text", true);
		start(at);
		data(77, QRTR_TYPE_DATA, 4, 0x01, 8);
		check("a service not known", true);
		start(at);
		data(3, QRTR_TYPE_DATA, 4, 0x24, 20);
		descs[3] = (descs[3] + sizeof(fifo) - 8) % sizeof(fifo);
		check("half a message", false);
		start(at);
		uint32_t wild[2] = { GLINK_CMD_INTENT, 0xffffffffu };
		put(wild, sizeof(wild));
		check("a count that cannot be", false);
		start(at);
		struct glink_msg closed = { GLINK_CMD_CLOSE, 1, 0 };
		put(&closed, sizeof(closed));
		check("a channel closed", true);
		start(at);
		for (int i = 0; i < 7; i++) {
			data(3, QRTR_TYPE_DATA, 4, 0x24, 8);
		}
		check("seven that wait", false);
		data(3, QRTR_TYPE_DATA, 4, 0x24, 8);
		check("eight that wait", true);
	}
	printf("glink_asleep_test: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}
