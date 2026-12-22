/* usbmux_host FD: drivers/board/usbmux_core.h on this computer, its packets on FD (SOCK_SEQPACKET): usbmux_test.py */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <unistd.h>

typedef int mux_socket;
static int device;
static uint8_t slots[2][16384];
static bool lent[2];

static int mux_connect(mux_socket *s, uint16_t port)
{
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	*s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (connect(*s, (struct sockaddr *)&to, sizeof(to)) != 0 && errno != EINPROGRESS) { close(*s); return -1; }
	return 0;
}
static int mux_connected(mux_socket s)
{
	struct sockaddr_in a; socklen_t n = sizeof(a); int e = 0; socklen_t m = sizeof(e);
	getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &m);
	return e ? -1 : getpeername(s, (struct sockaddr *)&a, &n) == 0;
}
static int moved(ssize_t n, bool in) { return n > 0 ? (int)n : n < 0 && (errno == EAGAIN || errno == EINTR) ? 0 : n == 0 && !in ? 0 : -1; }
static int mux_send(mux_socket s, const uint8_t *p, uint32_t n) { return moved(send(s, p, n, MSG_NOSIGNAL), false); }
static int mux_receive(mux_socket s, uint8_t *p, uint32_t n) { return moved(recv(s, p, n, 0), true); }
static void mux_close(mux_socket s) { close(s); }
static uint8_t *mux_slot(bool large) { if (lent[large]) abort(); lent[large] = true; return slots[large]; }
static void mux_put(uint8_t *slot, uint32_t n)
{
	lent[slot == slots[1]] = false;
	if (n > 16384 || (slot == slots[0] && n > 64)) abort();
	if (n != 0 && write(device, slot, n) != (ssize_t)n) exit(2);
}
static bool mux_room(void) { return true; }
static void *mux_alloc(uint32_t n) { return malloc(n); }
static void mux_free(void *p, uint32_t n) { (void)n; free(p); }
#include "../../../drivers/board/usbmux_core.h"

int main(int argc, char **argv)
{
	static uint8_t piece[65536];
	device = argc > 1 ? atoi(argv[1]) : -1;
	for (;;) {
		struct pollfd f = { .fd = device, .events = POLLIN };
		while (mux_serve()) { }
		if (poll(&f, 1, 1) > 0) {
			ssize_t n = read(device, piece, sizeof(piece));
			if (n <= 0) return 0;
			/* (as the controller's buffers cut it) */
			for (ssize_t at = 0; at < n; ) { uint32_t m = MIN(16384, (uint32_t)(n - at)); if (mux_feed(piece + at, m) != m) abort(); at += m; }
		}
	}
}
