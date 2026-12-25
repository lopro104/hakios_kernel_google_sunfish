/*
 * The Pixel 4a's USB port as a USB device: the SM7150's Synopsys DWC3 (3.20a, high speed; 0xa600000, Qualcomm's wrapper
 * at 0xa6f8800, its PHY left as the boot loaders set it up) with two functions: a vendor interface (ff/fe/02) with a pair
 * of bulk endpoints, which is how a computer's usbmuxd talks to an iPhone (usbmux_core.h: connections to iOS's own
 * servers on this phone's loopback), and a camera, which is iOS's own (BoardUSB.cpp: ptpd). The computer sees nothing on the cable until a program of ours has opened
 * /dev/hakios-usb and said who the phone is (userland/src/usb/main.c; HAKIOS_USB_ATTACH: the IDs and strings of the
 * device descriptor), and the phone goes from the bus when it closes the file.
 *
 *   usb_device=1   a look, reading only: the power domain, the clocks, the controller's state as it was left
 *   usb_device=2   /dev/hakios-usb, and the device while somebody has it open
 *
 * Three configurations, numbered as an iPhone's: 1 the camera alone, 2 the same (an iPhone has its sound there, we have
 * none), 3 the camera and, after it, the multiplexor. Apple's driver for Windows (AppleUsb.inf, AppleLowerFilter.sys)
 * takes the configuration the phone names (vendor request 0x45: 3) once iTunes' service runs, 1 until then, and looks for
 * the multiplexor on interface 1 only; with a single configuration it finds nothing. usbmuxd takes the last one that has it.
 *
 * kern.hakios.usb says how it stands. /dev/hakios-usb is root's, one at a time.
 *
 * With the cable out, the controller is stopped; plugged in again it is started from its reset (the driver this comes
 * from, of our Darwin 16.5 kernel, kept it running and was deaf after a replug). Interrupt 133 brings the events; with
 * nothing open no thread wakes. The controller's DMA does not snoop: buffers are cleaned and dropped by hand.
 *
 * Status: RUN ON THE PIXEL 4a (2026-12-22, iOS 27.3): Linux's usbmuxd takes it for an iPhone, ideviceinfo is answered by
 * lockdownd, 40 times in a row, and after the port was cut and restored; not paired, nothing large carried.
 *
 * Registers and the control transfers' states: Synopsys' as used by Linux's drivers/usb/dwc3 (gadget.c, ep0.c,
 * dwc3-qcom.c); offsets of the clocks: gcc-sdmmagpie.c.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/ioccom.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/kpi_socket.h>
#include <netinet/in.h>
#include <kern/kalloc.h>
#include <vm/vm_kern_xnu.h>

#include "kernel.h"
#include "board.h"
#include "cache.h"
#include "log.h"

HAKIOS_DEFINE_SAY(ml_get_interrupts_enabled())

/* (the same in userland/src/usb/main.c) */
struct hakios_usb_identity {
	uint16_t vendor, product, release;
	uint16_t zero;
	char     maker[64], name[64], serial[64];
};
#define HAKIOS_USB_ATTACH _IOW('U', 1, struct hakios_usb_identity)

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern int hakios_rpmh_vreg_set(const char *res, unsigned mv);  /* sm7150_rpmh.c */
extern bool hakios_pm6150_port_in_use(void);    /* pm6150_battery.c: something feeds the port */
/* the camera's pipes for iOS's ptpd (BoardUSB.cpp): 0 what the computer sends, 1 what it gets, 2 events */
extern void HakiosUSBCameraHost(bool there);
extern void HakiosUSBCameraDone(unsigned pipe, uint64_t ticket, bool well, uint32_t length);    /* (without usb_lock) */
bool hakios_usb_camera_move(unsigned pipe, void *bytes, uint32_t length, uint64_t ticket);
void hakios_usb_camera_drop(unsigned pipe);
void hakios_usb_camera_stall(unsigned pipe);
extern void HakiosUSBHost(bool there);          /* BoardUSB.cpp: AppleUSBDeviceMux in the I/O registry */

#define USB_INTID               (32 + 133)
#define GCC_PA                  0x00100000
#define GCC_USB30_PRIM_GDSCR    0x0f004         /* bit 31: on */
#define GCC_QUSB2PHY_PRIM_BCR   0x26000         /* bit 0: the PHY held in reset */
#define CLK_OFF                 (1u << 31)

/* the high-speed PHY (QUSB2, version 2), and what it is set to: as Linux's phy-qcom-qusb2.c has it for this one */
#define PHY_PA                  0x088e2000
#define PHY_POWERDOWN           0x210           /* bit 0: off; 2 and 1: its clamps */
#define PHY_STATUS              0x1a0           /* bit 0: ready */
#define PHY_TUNE1               0x240
static const struct { uint16_t at; uint8_t value; } phy_values[] = {
	{ 0x004, 0x03 }, { 0x18c, 0x7c }, { 0x02c, 0x80 }, { 0x184, 0x0a }, { 0x0b4, 0x19 }, { 0x194, 0x40 }, { 0x198, 0x20 },
	{ 0x214, 0x21 }, { 0x220, 0x00 }, { 0x224, 0x58 }, { PHY_TUNE1, 0x30 }, { 0x244, 0x29 }, { 0x248, 0xca },
	{ 0x24c, 0x04 }, { 0x250, 0x03 }, { 0x23c, 0x00 },
};

static const struct { const char *name; uint32_t at; } clocks[] = {
	{ "master", 0x0f010 }, { "cfg-noc-axi", 0x0502c }, { "aggre-axi", 0x8201c }, { "utmi", 0x0f018 },
	{ "sleep", 0x0f014 }, { "ahb2phy", 0x6a004 }, { "clkref", 0x8c010 },
};

#define DWC3_PA                 0x0a600000
#define DWC3_SIZE               0x10000
#define GCTL                    0xc110
#define GSNPSID                 0xc120
#define GUSB2PHYCFG             0xc200
#define   SUSPHY                (1u << 6)
#define GTXFIFOSIZ(n)           (0xc300 + 4 * (n))      /* where an IN endpoint's FIFO starts, and its words */
#define GEVNTADRLO              0xc400
#define GEVNTADRHI              0xc404
#define GEVNTSIZ                0xc408
#define GEVNTCOUNT              0xc40c
#define DCFG                    0xc700
#define DCTL                    0xc704
#define   RUN_STOP              (1u << 31)
#define   CSFTRST               (1u << 30)
#define DEVTEN                  0xc708
#define DSTS                    0xc70c
#define   HALTED                (1u << 22)
#define DALEPENA                0xc720
#define DEPCMDPAR2(n)           (0xc800 + 0x10 * (n))
#define DEPCMDPAR1(n)           (0xc804 + 0x10 * (n))
#define DEPCMDPAR0(n)           (0xc808 + 0x10 * (n))
#define DEPCMD(n)               (0xc80c + 0x10 * (n))
#define   CMDACT                (1u << 10)
#define   FORCERM               (1u << 11)
#define   SETEPCONFIG           1u
#define   SETTRANSFRESOURCE     2u
#define   SETSTALL              4u
#define   CLEARSTALL            5u
#define   STARTTRANSFER         6u
#define   ENDTRANSFER           8u
#define   DEPSTARTCFG           9u
#define QSCRATCH_HS_PHY_CTRL    0xf8810         /* (of the wrapper, from DWC3_PA) */
#define   UTMI_OTG_VBUS_VALID   (1u << 20)
#define   SW_SESSVLD_SEL        (1u << 28)
#define QSCRATCH_GENERAL_CFG    0xf8808
#define   PIPE_UTMI_CLK_SEL     (1u << 0)
#define   PIPE3_PHYSTATUS_SW    (1u << 3)
#define   PIPE_UTMI_CLK_DIS     (1u << 8)

#define TRB_HWO                 (1u << 0)
#define TRB_LST                 (1u << 1)
#define TRB_ISP                 (1u << 10)
#define TRB_IOC                 (1u << 11)
#define TRB_NORMAL              (1u << 4)
#define TRB_SETUP               (2u << 4)
#define TRB_STATUS2             (3u << 4)
#define TRB_STATUS3             (4u << 4)
#define TRB_DATA                (5u << 4)

/* the memory the controller reads and writes */
#define M_EVENTS                0x0000
#define M_EVENTS_SIZE           0x1000
#define M_TRB(ep)               (0x1000 + 0x40 * (ep))
#define M_SETUP                 0x1200
#define M_CONTROL               0x1400          /* 512 bytes */
#define M_RX(i)                 (0x4000 + RX_SIZE * (i))
#define RX_SIZE                 0x4000u
#define RX_BUFFERS              4u
#define M_LARGE(i)              (0x14000 + 0x4000 * (i))        /* packets to the computer: MUX_PACKET, or 64 bytes */
#define LARGE                   8u
#define M_SMALL(i)              (0x34000 + 0x40 * (i))
#define SMALL                   64u
#define M_CAMERA(pipe)          (0x38000 + CAMERA_SIZE * (pipe))
#define CAMERA_SIZE             0x10000u
#define M_SIZE                  (0x38000 + 3 * CAMERA_SIZE)

#define EP_OUT                  2u              /* 0x01, bulk, from the computer */
#define EP_IN                   3u              /* 0x81, bulk, to it */
#define PTP_OUT                 4u              /* 0x02, the camera's: bulk */
#define PTP_IN                  5u              /* 0x82 */
#define PTP_EVENTS              7u              /* 0x83, interrupt: we have none to tell */
#define ENDPOINTS               8u
#define CONFIGURATIONS          3u

static LCK_GRP_DECLARE(usb_group, "hakios-usb");
static LCK_MTX_DECLARE(usb_lock, &usb_group);

/* all of it under usb_lock */
static vm_offset_t dwc, scratch, memory;
static uint64_t memory_pa;
static struct hakios_usb_identity identity;
static bool opened, attached;                   /* the file; and who the phone is said */
static bool running, configured;                /* (configured: with the multiplexor) */
static uint8_t chosen;                          /* the configuration, 0: none */
static bool suspended;                          /* the computer sleeps, or has put the port to sleep */
static enum { CONTROL_SETUP, CONTROL_DATA, CONTROL_WAIT2, CONTROL_WAIT3, CONTROL_STATUS } control;
static uint32_t event_at;
static uint8_t resource[ENDPOINTS];                     /* of each endpoint's transfer under way */
static bool busy[ENDPOINTS];
static struct { uint32_t length, taken; bool full; } rx[RX_BUFFERS];
static unsigned rx_arming, rx_reading;          /* the next buffer to fill, the next to read */
static uint32_t host_count;                     /* the computer came or went, counted */
static bool tx_empty_after;
static bool slot_used[LARGE + SMALL];           /* the large ones first */
static struct { uint16_t slot; uint16_t length; } tx[LARGE + SMALL];    /* to be sent, in order */
static unsigned tx_first, tx_count;             /* (the first is under way while the endpoint is busy) */
static uint64_t bytes_in, bytes_out;

static char found[400];                         /* how the boot loaders left it (the kernel's log has wrapped by the time one looks) */
static char phy_was[100];
static unsigned starts;

static int usb_chan;                            /* the thread */
static _Atomic bool ring;                       /* something for it to look at */
static bool interrupts;

static inline uint32_t
rd(uint32_t at)
{
	return *(volatile uint32_t *)(dwc + at);
}

static inline void
wr(uint32_t at, uint32_t value)
{
	hakios_barrier();
	*(volatile uint32_t *)(dwc + at) = value;
	hakios_barrier();
}

static bool
command(unsigned ep, uint32_t what, uint32_t p0, uint32_t p1, uint32_t p2)
{
	static unsigned said;
	uint32_t v = CMDACT;

	wr(DEPCMDPAR0(ep), p0);
	wr(DEPCMDPAR1(ep), p1);
	wr(DEPCMDPAR2(ep), p2);
	wr(DEPCMD(ep), what | CMDACT);
	for (int i = 0; i < 1000 && ((v = rd(DEPCMD(ep))) & CMDACT); i++) {
		delay(1);
	}
	if ((v & CMDACT) || ((v >> 12) & 0xf)) {
		if (said++ < 20) {
			say("usb: endpoint %u, command %#x: %s (%#x)\n", ep, what, (v & CMDACT) ? "no answer" : "refused", v);
		}
		return false;
	}
	return true;
}

/* one transfer on endpoint `ep': `length' bytes at `at' of the memory above */
static bool
transfer(unsigned ep, uint32_t at, uint32_t length, uint32_t kind)
{
	volatile uint32_t *trb = (volatile uint32_t *)(memory + M_TRB(ep));
	const uint64_t pa = memory_pa + at, trb_pa = memory_pa + M_TRB(ep);

	if (length != 0) {
		hakios_cache_flush(memory + at, memory + at + length);
	}
	trb[0] = (uint32_t)pa;
	trb[1] = (uint32_t)(pa >> 32);
	trb[2] = length;
	trb[3] = kind | TRB_HWO | TRB_LST | TRB_ISP | TRB_IOC;
	hakios_cache_flush((uintptr_t)trb, (uintptr_t)trb + 16);
	if (!command(ep, STARTTRANSFER, (uint32_t)(trb_pa >> 32), (uint32_t)trb_pa, 0)) {
		return false;
	}
	resource[ep] = (rd(DEPCMD(ep)) >> 16) & 0x7f;
	busy[ep] = true;
	return true;
}

/* how much of a transfer of `length' was not done */
static uint32_t
left_of(unsigned ep)
{
	volatile uint32_t *trb = (volatile uint32_t *)(memory + M_TRB(ep));

	hakios_cache_flush((uintptr_t)trb, (uintptr_t)trb + 16);
	return trb[2] & 0xffffffu;
}

static void
transfer_end(unsigned ep)
{
	if (busy[ep]) {
		(void)command(ep, ENDTRANSFER | FORCERM | (uint32_t)resource[ep] << 16, 0, 0, 0);
		busy[ep] = false;
		delay(100);
	}
}

/* the next buffer to the controller */
static void
rx_arm(void)
{
	if (configured && !busy[EP_OUT] && !rx[rx_arming].full) {
		(void)transfer(EP_OUT, M_RX(rx_arming), RX_SIZE, TRB_NORMAL);
	}
}

/* ---- what usbmux_core.h needs ---- */

typedef socket_t mux_socket;

static void wake(void);

static void
socket_says(__unused socket_t so, __unused void *cookie, __unused int wait)
{
	wake();
}

static int
mux_connect(mux_socket *s, uint16_t to)
{
	struct sockaddr_in a = { .sin_len = sizeof(a), .sin_family = AF_INET, .sin_port = htons(to),
	                         .sin_addr = { .s_addr = htonl(INADDR_LOOPBACK) } };
	errno_t error;
	int one = 1;

	if (sock_socket(PF_INET, SOCK_STREAM, IPPROTO_TCP, socket_says, NULL, s) != 0) {
		return -1;
	}
	(void)sock_setsockopt(*s, IPPROTO_TCP, 1 /* TCP_NODELAY */, &one, sizeof(one));
	error = sock_connect(*s, (struct sockaddr *)&a, MSG_DONTWAIT);
	if (error != 0 && error != EINPROGRESS) {
		sock_close(*s);
		return -1;
	}
	return 0;
}

static int
mux_connected(mux_socket s)
{
	int error = 0, size = sizeof(error);

	if (sock_isconnected(s)) {
		return 1;
	}
	(void)sock_getsockopt(s, SOL_SOCKET, SO_ERROR, &error, &size);
	return error != 0 ? -1 : 0;
}

static int
mux_send(mux_socket s, uint8_t *p, uint32_t n)
{
	struct iovec v = { .iov_base = p, .iov_len = n };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1 };
	size_t sent = 0;
	errno_t error = sock_send(s, &m, MSG_DONTWAIT, &sent);

	return sent != 0 ? (int)sent : error == 0 || error == EWOULDBLOCK || error == ENOBUFS ? 0 : -1;
}

static int
mux_receive(mux_socket s, uint8_t *p, uint32_t n)
{
	struct iovec v = { .iov_base = p, .iov_len = n };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1 };
	size_t got = 0;
	errno_t error = sock_receive(s, &m, MSG_DONTWAIT, &got);

	return got != 0 ? (int)got : error == EWOULDBLOCK ? 0 : -1;    /* (none, without an error: the server closed) */
}

static void
mux_close(mux_socket s)
{
	if (s != NULL) {
		(void)sock_setupcall(s, NULL, NULL);
		sock_close(s);
	}
}

static uint8_t *
mux_slot(bool large)
{
	for (unsigned i = large ? 0 : LARGE; i < (large ? LARGE : LARGE + SMALL); i++) {
		if (!slot_used[i]) {
			slot_used[i] = true;
			return (uint8_t *)memory + (large ? M_LARGE(i) : M_SMALL(i - LARGE));
		}
	}
	return NULL;
}

static bool
mux_room(void)
{
	unsigned n = 0;

	for (unsigned i = LARGE; i < LARGE + SMALL && n < 2; i++) {
		n += !slot_used[i];
	}
	return n == 2;
}

static uint32_t
slot_at(unsigned slot)
{
	return slot < LARGE ? M_LARGE(slot) : M_SMALL(slot - LARGE);
}

/* the first packet waiting goes to the endpoint, if that is idle */
static void
tx_go(void)
{
	if (configured && !busy[EP_IN] && tx_count != 0) {
		tx_empty_after = tx[tx_first].length % 512 == 0;
		(void)transfer(EP_IN, slot_at(tx[tx_first].slot), tx[tx_first].length, TRB_NORMAL);
	}
}

static void
mux_put(uint8_t *at, uint32_t length)
{
	const uint32_t offset = (uint32_t)((vm_offset_t)at - memory);
	const unsigned slot = offset < M_SMALL(0) ? (offset - M_LARGE(0)) / 0x4000 : LARGE + (offset - M_SMALL(0)) / 0x40;

	if (length == 0 || !configured) {
		slot_used[slot] = false;
		return;
	}
	tx[(tx_first + tx_count) % (LARGE + SMALL)].slot = (uint16_t)slot;
	tx[(tx_first + tx_count) % (LARGE + SMALL)].length = (uint16_t)length;
	tx_count++;                             /* (never more than there are slots) */
	tx_go();
}

static void *
mux_alloc(uint32_t n)
{
	return kalloc_data(n, Z_WAITOK);
}

static void
mux_free(void *p, uint32_t n)
{
	if (p != NULL) {
		kfree_data(p, n);
	}
}

#include "usbmux_core.h"

/*
 * ---- the camera: its three pipes are a program's (iOS's own ptpd, through BoardUSB.cpp) ----
 *
 * One transfer at a time on each, carried in pieces through the controller's memory. Until the program asks for what the
 * computer sends, the computer's packets are not taken, and it waits. Who gave the bytes is told once that they are done,
 * or dropped; from hakios_usb_camera_drop() on they are not touched.
 */
#define CAMERA_PIPES    3u
#define CAMERA_TOLD     16u

static const uint8_t camera_endpoint[CAMERA_PIPES] = { PTP_OUT, PTP_IN, PTP_EVENTS };
static struct { uint8_t *bytes; uint32_t length, moved, piece; uint64_t ticket; bool there; } camera[CAMERA_PIPES];
static struct { uint64_t ticket; uint32_t length; uint8_t pipe; bool well; } camera_told[CAMERA_TOLD];
static unsigned camera_told_count;              /* to be said once usb_lock is let go */

static void
camera_done(unsigned pipe, bool well)
{
	if (!camera[pipe].there) {
		return;
	}
	camera[pipe].there = false;
	camera[pipe].bytes = NULL;
	/* (always room: a pipe has one transfer, and takes no other before the last one's end is said) */
	camera_told[camera_told_count].ticket = camera[pipe].ticket;
	camera_told[camera_told_count].length = camera[pipe].moved;
	camera_told[camera_told_count].pipe = (uint8_t)pipe;
	camera_told[camera_told_count].well = well;
	camera_told_count++;
	wake();
}

static void
camera_go(unsigned pipe)
{
	const unsigned ep = camera_endpoint[pipe];
	uint32_t piece;

	if (chosen == 0 || busy[ep] || !camera[pipe].there) {
		return;
	}
	piece = MIN(camera[pipe].length - camera[pipe].moved, CAMERA_SIZE);
	if (pipe == 0) {
		piece &= ~511u;                 /* (whole packets: `length' is, hakios_usb_camera_move()) */
	} else if (piece != 0) {
		memcpy((void *)(memory + M_CAMERA(pipe)), camera[pipe].bytes + camera[pipe].moved, piece);
	}
	camera[pipe].piece = piece;
	if (!transfer(ep, M_CAMERA(pipe), piece, TRB_NORMAL)) {
		camera_done(pipe, false);
	}
}

static void
camera_came(unsigned pipe)
{
	uint32_t moved = camera[pipe].piece;

	if (!camera[pipe].there) {
		return;
	}
	if (pipe == 0) {
		moved -= MIN(left_of(PTP_OUT), moved);
		hakios_cache_flush(memory + M_CAMERA(0), memory + M_CAMERA(0) + CAMERA_SIZE);
		memcpy(camera[0].bytes + camera[0].moved, (const void *)(memory + M_CAMERA(0)), moved);
	}
	camera[pipe].moved += moved;
	if (camera[pipe].moved == camera[pipe].length || moved < camera[pipe].piece) {
		camera_done(pipe, true);        /* (a short packet ends what the computer sends) */
	} else {
		camera_go(pipe);
	}
}

/* `length' bytes at `bytes', which stay there until HakiosUSBCameraDone(ticket) or hakios_usb_camera_drop() */
bool
hakios_usb_camera_move(unsigned pipe, void *bytes, uint32_t length, uint64_t ticket)
{
	bool taken = false;

	if (pipe >= CAMERA_PIPES || (pipe == 0 && length < 512)) {
		return false;
	}
	lck_mtx_lock(&usb_lock);
	for (unsigned i = 0; i < camera_told_count; i++) {
		if (camera_told[i].pipe == pipe) {
			goto out;
		}
	}
	if (chosen != 0 && !camera[pipe].there) {
		camera[pipe].bytes = bytes;
		camera[pipe].length = pipe == 0 ? length & ~511u : length;
		camera[pipe].moved = 0;
		camera[pipe].ticket = ticket;
		camera[pipe].there = taken = true;
		camera_go(pipe);
	}
out:
	lck_mtx_unlock(&usb_lock);
	return taken;
}

void
hakios_usb_camera_drop(unsigned pipe)
{
	if (pipe >= CAMERA_PIPES) {
		return;
	}
	lck_mtx_lock(&usb_lock);
	if (camera[pipe].there) {
		transfer_end(camera_endpoint[pipe]);
		camera_done(pipe, false);
	}
	lck_mtx_unlock(&usb_lock);
}

/* the computer's next packet there is refused, until it clears the endpoint */
void
hakios_usb_camera_stall(unsigned pipe)
{
	if (pipe >= CAMERA_PIPES) {
		return;
	}
	hakios_usb_camera_drop(pipe);
	lck_mtx_lock(&usb_lock);
	if (chosen != 0) {
		(void)command(camera_endpoint[pipe], SETSTALL, 0, 0, 0);
	}
	lck_mtx_unlock(&usb_lock);
}

/* everything that can be done now, both ways */
static void
carry(void)
{
	bool more;

	do {
		more = false;
		(void)mux_feed((const uint8_t *)memory, 0);     /* (what had to wait for room) */
		while (rx[rx_reading].full && mux_room()) {
			const uint32_t taken = mux_feed((const uint8_t *)memory + M_RX(rx_reading) + rx[rx_reading].taken,
			    rx[rx_reading].length - rx[rx_reading].taken);

			more = true;
			rx[rx_reading].taken += taken;
			if (rx[rx_reading].taken < rx[rx_reading].length) {
				break;
			}
			rx[rx_reading].full = false;
			rx_reading = (rx_reading + 1) % RX_BUFFERS;
			rx_arm();
		}
		more = mux_serve() || more;
	} while (more && mux_room());
}

static void
control_setup(void)
{
	control = CONTROL_SETUP;
	(void)transfer(0, M_SETUP, 8, TRB_SETUP);
}

/* the computer is not there any more, or anew: nothing said before counts */
static void
host_gone(void)
{
	const bool had = configured, had_any = chosen != 0;

	configured = false;
	chosen = 0;
	for (unsigned ep = EP_OUT; ep < ENDPOINTS; ep++) {
		transfer_end(ep);
	}
	for (unsigned pipe = 0; pipe < CAMERA_PIPES; pipe++) {
		camera_done(pipe, false);
	}
	if (had_any) {
		HakiosUSBCameraHost(false);
	}
	if (had) {
		HakiosUSBHost(false);
	}
	bzero(rx, sizeof(rx));
	bzero(slot_used, sizeof(slot_used));
	rx_arming = rx_reading = 0;
	tx_first = tx_count = 0;
	tx_empty_after = false;
	mux_reset();
	host_count++;
}

static bool
endpoint(unsigned ep, uint32_t type, uint32_t packet, bool again)
{
	const uint32_t fifo = (ep & 1) ? ep >> 1 : 0;

	/*
	 * (events: transfer complete; on the control endpoint also "not ready", which asks for the status stage. The interval
	 * of an interrupt endpoint: 2^9 of 125 us, as its descriptor says)
	 */
	return command(ep, SETEPCONFIG, type << 1 | packet << 3 | fifo << 17 | (again ? 2u << 30 : 0),
	           1u << 8 | (ep < 2 ? 1u << 10 : 0) | (type == 3 ? 9u << 16 : 0) | ep << 25, 0) &&
	       (again || command(ep, SETTRANSFRESOURCE, 1, 0, 0));
}

static bool
configure(uint8_t which)
{
	const bool with_mux = which == CONFIGURATIONS;
	uint32_t enabled = 3;

	host_gone();
	wr(DALEPENA, enabled);
	if (which == 0) {
		return true;
	}
	if (!command(0, DEPSTARTCFG | 2u << 16, 0, 0, 0)) {
		return false;
	}
	for (unsigned ep = with_mux ? EP_OUT : PTP_OUT; ep < ENDPOINTS; ep++) {
		if (ep == 6) {
			continue;
		}
		if (!(ep == PTP_EVENTS ? endpoint(ep, 3, 64, false) : endpoint(ep, 2, 512, false))) {
			return false;
		}
		(void)command(ep, CLEARSTALL, 0, 0, 0);
		enabled |= 1u << ep;
	}
	wr(DALEPENA, enabled);
	chosen = which;
	configured = with_mux;
	if (with_mux) {
		rx_arm();
		HakiosUSBHost(true);
	}
	HakiosUSBCameraHost(true);
	return true;
}

/*
 * The computer begins this endpoint's packets at DATA0 again (after CLEAR_FEATURE or SET_INTERFACE), and so must we: a
 * packet under way is sent anew, what the camera was sending is dropped.
 */
static void
endpoint_again(unsigned ep)
{
	if (chosen == 0 || ep < EP_OUT || ep >= ENDPOINTS || ep == 6 || (!configured && ep < PTP_OUT)) {
		return;
	}
	transfer_end(ep);
	(void)command(ep, CLEARSTALL, 0, 0, 0);
	if (ep == PTP_OUT) {
		camera_go(0);
	} else if (ep > PTP_OUT) {
		camera_done(ep == PTP_IN ? 1 : 2, false);
	}
	rx_arm();
	tx_go();
}

static uint32_t
configuration_descriptor(uint8_t which, uint8_t *out)
{
	static const uint8_t camera[] = {
		9, 4, 0, 0, 3, 6, 1, 1, 4,
		7, 5, 0x82, 2, 0x00, 0x02, 0,
		7, 5, 0x02, 2, 0x00, 0x02, 0,
		7, 5, 0x83, 3, 0x40, 0x00, 10,
	}, multiplexor[] = {
		9, 4, 1, 0, 2, 0xff, 0xfe, 0x02, 6,
		7, 5, 0x81, 2, 0x00, 0x02, 0,
		7, 5, 0x01, 2, 0x00, 0x02, 0,
	};
	const bool with_mux = which == CONFIGURATIONS;
	const uint8_t length = (uint8_t)(9 + sizeof(camera) + (with_mux ? sizeof(multiplexor) : 0));
	const uint8_t head[9] = { 9, 2, length, 0, with_mux ? 2 : 1, which, with_mux ? 5 : 4, 0x80, 250 };     /* 500 mA */

	memcpy(out, head, sizeof(head));
	memcpy(out + 9, camera, sizeof(camera));
	if (with_mux) {
		memcpy(out + 9 + sizeof(camera), multiplexor, sizeof(multiplexor));
	}
	return length;
}

static uint32_t
string_descriptor(unsigned which, uint8_t *out)
{
	const char *text = which == 1 ? identity.maker : which == 2 ? identity.name : which == 3 ? identity.serial :
	    which == 4 ? "PTP" : which == 5 ? "PTP + Apple Mobile Device" : which == 6 ? "Apple USB Multiplexor" : "";
	uint32_t n = 2;

	if (which == 0) {
		out[n++] = 0x09;                /* US English */
		out[n++] = 0x04;
	} else if (which > 6) {
		return 0;
	}
	for (; *text != 0 && n < 2 + 2 * 63; text++) {
		out[n++] = (uint8_t)*text;
		out[n++] = 0;
	}
	out[0] = (uint8_t)n;
	out[1] = 3;
	return n;
}

/* a request on the control endpoint */
static void
request(void)
{
	const uint8_t *s = (const uint8_t *)(memory + M_SETUP);
	uint8_t *data = (uint8_t *)(memory + M_CONTROL);
	uint8_t type, what;
	uint16_t value, index, length;
	uint32_t n = 0;
	bool ok = true;

	hakios_cache_flush(memory + M_SETUP, memory + M_SETUP + 8);
	type = s[0];
	what = s[1];
	value = (uint16_t)(s[2] | s[3] << 8);
	index = (uint16_t)(s[4] | s[5] << 8);
	length = (uint16_t)(s[6] | s[7] << 8);
	bzero(data, 128);
	if ((type & 0x60) == 0x40 && (type & 0x80) && what == 0x45) {
		/* usbmuxd: which set of configurations is this? 3:3:3:0 is the first. Windows: which one is wanted? The first byte */
		data[0] = data[1] = data[2] = 3;
		n = 4;
	} else if (type == 0xa1 && what == 0x67 && chosen != 0) {       /* the camera: how does it stand? 4 bytes, well */
		data[0] = 4;
		data[2] = 0x01;
		data[3] = 0x20;
		n = 4;
	} else if ((type & 0x60) != 0) {
		ok = false;
	} else if (what == 6 && (value >> 8) == 1) {    /* GET_DESCRIPTOR */
		const uint8_t device[18] = { 18, 1, 0x00, 0x02, 0, 0, 0, 64, (uint8_t)identity.vendor, (uint8_t)(identity.vendor >> 8),
			                     (uint8_t)identity.product, (uint8_t)(identity.product >> 8), (uint8_t)identity.release,
			                     (uint8_t)(identity.release >> 8), 1, 2, 3, CONFIGURATIONS };

		memcpy(data, device, n = sizeof(device));
	} else if (what == 6 && (value >> 8) == 2) {
		ok = (value & 0xff) < CONFIGURATIONS;
		n = ok ? configuration_descriptor((uint8_t)((value & 0xff) + 1), data) : 0;
	} else if (what == 6 && (value >> 8) == 3) {
		ok = (n = string_descriptor(value & 0xff, data)) != 0;
	} else if (what == 5) {                         /* SET_ADDRESS (the controller waits for the status stage) */
		wr(DCFG, (rd(DCFG) & ~(0x7fu << 3)) | (value & 0x7fu) << 3);
	} else if (what == 9) {                         /* SET_CONFIGURATION */
		ok = value <= CONFIGURATIONS && configure((uint8_t)value);
	} else if (what == 8) {
		data[0] = chosen;
		n = 1;
	} else if (what == 0) {                         /* GET_STATUS */
		n = 2;
	} else if (what == 10) {                        /* GET_INTERFACE */
		n = 1;
	} else if (what == 1 && type == 2 && value == 0) {      /* CLEAR_FEATURE: an endpoint's halt */
		endpoint_again((index & 0xfu) << 1 | (index >> 7 & 1));
	} else if (what == 11) {                        /* SET_INTERFACE: each has one setting */
		ok = value == 0 && index < (configured ? 2 : chosen != 0 ? 1 : 0);
		for (unsigned ep = index == 0 ? PTP_OUT : EP_OUT; ok && ep < (index == 0 ? ENDPOINTS : PTP_OUT); ep++) {
			endpoint_again(ep);
		}
	} else if (what != 1 && what != 3) {            /* (other features: taken as they are) */
		ok = false;
	}
	if (!ok || (length != 0 && !(type & 0x80))) {   /* (no request of ours brings data) */
		(void)command(0, SETSTALL, 0, 0, 0);
		control_setup();
	} else if (length == 0) {
		control = CONTROL_WAIT2;
	} else {
		control = CONTROL_DATA;
		(void)transfer(1, M_CONTROL, MIN(n, length), TRB_DATA);
	}
}

static void
event(uint32_t e)
{
	const unsigned ep = (e >> 1) & 0x1f, type = (e >> 6) & 0xf, status = (e >> 12) & 0xf;

	suspended = (e & 1) && ((e >> 8) & 0xf) == 6;   /* (anything else said on the bus: it is awake) */
	if (e & 1) {
		switch ((e >> 8) & 0xf) {
		case 0:                         /* disconnected */
		case 1:                         /* bus reset */
			host_gone();
			if (control != CONTROL_SETUP) {
				transfer_end(0);
				transfer_end(1);
				control_setup();
			}
			wr(DCFG, rd(DCFG) & ~(0x7fu << 3));
			break;
		case 2:                         /* connected: the speed is known now, and with it the packet */
			(void)endpoint(0, 0, 64, true);
			(void)endpoint(1, 0, 64, true);
			say("usb: on a bus (speed %u)\n", rd(DSTS) & 7);
			break;
		default:
			break;
		}
		return;
	}
	if (ep >= ENDPOINTS) {
		return;
	}
	if (type == 1) {                        /* the transfer is done */
		busy[ep] = false;
		if (ep == EP_OUT && configured) {
			uint32_t length = RX_SIZE - MIN(left_of(ep), RX_SIZE);

			if (length != 0) {      /* (an empty packet that only ended a transfer: nothing) */
				rx[rx_arming].length = length;
				rx[rx_arming].taken = 0;
				rx[rx_arming].full = true;
				hakios_cache_flush(memory + M_RX(rx_arming), memory + M_RX(rx_arming) + length);
				bytes_in += length;
				rx_arming = (rx_arming + 1) % RX_BUFFERS;
			}
			rx_arm();
		} else if (ep == EP_IN && configured) {
			if (tx_empty_after) {
				tx_empty_after = false;
				(void)transfer(EP_IN, M_CONTROL, 0, TRB_NORMAL);
			} else if (tx_count != 0) {
				bytes_out += tx[tx_first].length;
				slot_used[tx[tx_first].slot] = false;
				tx_first = (tx_first + 1) % (LARGE + SMALL);
				tx_count--;
				tx_go();
			}
		} else if (ep >= PTP_OUT && chosen != 0) {
			camera_came(ep == PTP_OUT ? 0 : ep == PTP_IN ? 1 : 2);
		} else if (ep < 2 && control == CONTROL_SETUP) {
			request();
		} else if (ep < 2 && control == CONTROL_DATA) {
			control = CONTROL_WAIT3;
		} else if (ep < 2 && control == CONTROL_STATUS) {
			control_setup();
		}
	} else if (type == 3 && status == 2 && ep < 2 && (control == CONTROL_WAIT2 || control == CONTROL_WAIT3)) {
		const uint32_t kind = control == CONTROL_WAIT3 ? TRB_STATUS3 : TRB_STATUS2;

		control = CONTROL_STATUS;
		(void)transfer(ep, M_CONTROL, 0, kind);
	}
}

/* what the controller has to tell; true when it had something */
static bool
events(void)
{
	uint32_t count = rd(GEVNTCOUNT) & 0xffff;

	if (count == 0) {
		return false;
	}
	hakios_cache_flush(memory + M_EVENTS, memory + M_EVENTS + M_EVENTS_SIZE);
	for (uint32_t done = 0; done < count; done += 4) {
		event(*(volatile uint32_t *)(memory + M_EVENTS + event_at));
		event_at = (event_at + 4) % M_EVENTS_SIZE;
	}
	wr(GEVNTCOUNT, count);
	return true;
}

/* powered and clocked? (a register of a block that is not hangs the bus) */
static vm_offset_t gcc;

static bool
powered(bool tell)
{
	uint32_t domain;
	bool on;

	if (gcc == 0 && (gcc = ml_io_map(GCC_PA, 0x90000)) == 0) {
		return false;
	}
	domain = *(volatile uint32_t *)(gcc + GCC_USB30_PRIM_GDSCR);
	on = (domain & (1u << 31)) != 0;
	if (tell) {
		say("usb: power domain %#x (%s)\n", domain, on ? "on" : "off");
	}
	for (size_t i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++) {
		uint32_t v = *(volatile uint32_t *)(gcc + clocks[i].at);

		on = on && (i > 3 || !(v & CLK_OFF));
		if (tell) {
			say("usb: clock %-12s %#x (%s)\n", clocks[i].name, v, (v & CLK_OFF) ? "off" : "on");
		}
	}
	return on;
}

static bool
wait_clear(uint32_t at, uint32_t bits, uint32_t want)
{
	for (int i = 0; i < 500; i++) {
		if ((rd(at) & bits) == want) {
			return true;
		}
		IOSleep(1);
	}
	return false;
}

static void
session(bool on)
{
	uint32_t v = *(volatile uint32_t *)scratch;

	v = on ? v | UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL : v & ~UTMI_OTG_VBUS_VALID;
	*(volatile uint32_t *)scratch = v;
	hakios_barrier();
}

/*
 * The PHY from its reset on, at every start of the controller: only a boot loader that talked over USB itself (fastboot)
 * leaves it running; after a start from the phone's own storage it is off, and the controller answers no command.
 */
static bool
phy_start(void)
{
	static vm_offset_t phy;
	uint32_t status = 0;

	if (gcc == 0 || (phy == 0 && (phy = ml_io_map(PHY_PA, 0x1000)) == 0)) {
		return false;
	}
#define PHY(at) (*(volatile uint32_t *)(phy + (at)))
	snprintf(phy_was, sizeof(phy_was), "PHY was: status %#x, power %#x, tune %#x, clock %#x", PHY(PHY_STATUS),
	    PHY(PHY_POWERDOWN), PHY(PHY_TUNE1), *(volatile uint32_t *)(scratch - QSCRATCH_HS_PHY_CTRL + QSCRATCH_GENERAL_CFG));
	*(volatile uint32_t *)(gcc + GCC_QUSB2PHY_PRIM_BCR) |= 1;
	hakios_barrier();
	delay(500);
	*(volatile uint32_t *)(gcc + GCC_QUSB2PHY_PRIM_BCR) &= ~1u;
	hakios_barrier();
	delay(100);
	PHY(PHY_POWERDOWN) |= 7;
	hakios_barrier();
	for (size_t i = 0; i < sizeof(phy_values) / sizeof(phy_values[0]); i++) {
		PHY(phy_values[i].at) = phy_values[i].value;
	}
	hakios_barrier();
	PHY(PHY_POWERDOWN) &= ~1u;
	hakios_barrier();
	delay(150);
	for (int i = 0; i < 50 && !((status = PHY(PHY_STATUS)) & 1); i++) {
		delay(100);
	}
#undef PHY
	if (!(status & 1)) {
		say("usb: the PHY does not get ready (%#x)\n", status);
	}
	return (status & 1) != 0;
}

/* the controller's clock from the high-speed PHY: the USB 3 one, which it waits for otherwise, is not started here */
static void
clock_from_phy(void)
{
	volatile uint32_t *general = (volatile uint32_t *)(scratch - QSCRATCH_HS_PHY_CTRL + QSCRATCH_GENERAL_CFG);

	*general |= PIPE_UTMI_CLK_DIS;
	hakios_barrier();
	delay(100);
	*general |= PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW;
	hakios_barrier();
	delay(100);
	*general &= ~PIPE_UTMI_CLK_DIS;
	hakios_barrier();
	delay(100);
}

/* the PHY's three supplies (LDOs 4, 11 and 17 of the PM6150), voted for by us: asked for once, if it does not get ready */
static void
phy_supplies(void)
{
	static bool asked;

	if (!asked) {
		asked = true;
		(void)hakios_rpmh_vreg_set("ldoa4", 880);
		(void)hakios_rpmh_vreg_set("ldoa11", 1800);
		(void)hakios_rpmh_vreg_set("ldoa17", 3100);
		delay(1000);
	}
}

static bool
start(void)
{
	wr(DCTL, rd(DCTL) & ~RUN_STOP);
	(void)wait_clear(DSTS, HALTED, HALTED);
	if (!phy_start()) {
		phy_supplies();
		if (!phy_start()) {
			return false;
		}
	}
	clock_from_phy();
	wr(DCTL, CSFTRST);
	if (!wait_clear(DCTL, CSFTRST, 0)) {
		say("usb: the controller's reset does not end\n");
		return false;
	}
	bzero((void *)memory, M_RX(0));
	hakios_cache_flush(memory, memory + M_RX(0));
	bzero(busy, sizeof(busy));
	configured = suspended = false;
	chosen = 0;
	event_at = 0;
	wr(GUSB2PHYCFG, rd(GUSB2PHYCFG) & ~SUSPHY);
	wr(GEVNTADRLO, (uint32_t)(memory_pa + M_EVENTS));
	wr(GEVNTADRHI, (uint32_t)((memory_pa + M_EVENTS) >> 32));
	wr(GEVNTSIZ, M_EVENTS_SIZE | (interrupts ? 0 : 1u << 31));
	wr(GEVNTCOUNT, rd(GEVNTCOUNT) & 0xffff);
	wr(DCFG, rd(DCFG) & ~(7u | 0x7fu << 3));        /* high speed, address 0 */
	wr(DEVTEN, 0x57);                               /* disconnected, reset, connected, resumed, suspended */
	if (!command(0, DEPSTARTCFG, 0, 0, 0) || !endpoint(0, 0, 64, false) || !endpoint(1, 0, 64, false)) {
		return false;
	}
	wr(DALEPENA, 0x3);
	control_setup();
	session(true);
	wr(DCTL, rd(DCTL) | RUN_STOP);
	if (!wait_clear(DSTS, HALTED, 0)) {
		say("usb: the controller does not start (DSTS %#x)\n", rd(DSTS));
		return false;
	}
	return true;
}

static void
stop(void)
{
	host_gone();
	transfer_end(0);
	transfer_end(1);
	wr(DALEPENA, 0);
	wr(DCTL, rd(DCTL) & ~RUN_STOP);
	wr(GEVNTCOUNT, rd(GEVNTCOUNT) & 0xffff);        /* (it does not halt with events not taken) */
	if (!wait_clear(DSTS, HALTED, HALTED)) {
		say("usb: the controller does not stop (DSTS %#x)\n", rd(DSTS));
	}
	wr(GEVNTSIZ, 1u << 31);
	session(false);
}

static void
wake(void)
{
	ring = true;
	thread_wakeup(&usb_chan);
}

/* pm6150_battery.c: the cable went in or out */
void
hakios_usb_port_changed(void)
{
	wake();
}

static void
usb_interrupt(__unused void *context, uint32_t intid)
{
	gic_v3_spi_mask(intid);                 /* (level: quiet until the thread has taken the events) */
	wake();
}

static void
usb_thread(__unused void *parameter, __unused wait_result_t result)
{
	unsigned failures = 0;

	HakiosUSBCameraHost(false);             /* (the camera's service, there from the start) */
	for (;;) {
		typeof(camera_told[0]) told[CAMERA_TOLD];
		unsigned count;
		bool want;

		ring = false;
		lck_mtx_lock(&usb_lock);
		want = opened && attached && hakios_pm6150_port_in_use();
		if (want && !running && failures < 3) {
			if (powered(false) && start()) {
				running = true;
				failures = 0;
				starts++;
				say("usb: the phone is on the cable as a device (%04x:%04x)\n", identity.vendor, identity.product);
			} else {
				failures++;
				(void)powered(true);
				say("usb: the device could not be started (%u of 3)\n", failures);
			}
		} else if (!want && running) {
			stop();
			running = false;
			say("usb: off the cable (%llu bytes in, %llu out)\n", bytes_in, bytes_out);
		}
		if (running) {
			(void)events();
			carry();
			/* the controller may have more meanwhile. Taken here, no interrupt comes for it: carried at once */
			if (events()) {
				ring = true;
			}
		}
		if (!opened) {
			failures = 0;
		}
		want = running;
		count = camera_told_count;
		memcpy(told, camera_told, count * sizeof(told[0]));
		camera_told_count = 0;
		lck_mtx_unlock(&usb_lock);
		for (unsigned i = 0; i < count; i++) {
			HakiosUSBCameraDone(told[i].pipe, told[i].ticket, told[i].well, told[i].length);
		}

		if (want && !interrupts) {
			uint64_t deadline;

			clock_interval_to_deadline(1, NSEC_PER_MSEC, &deadline);
			assert_wait_deadline(&usb_chan, THREAD_UNINT, deadline);
		} else {
			assert_wait(&usb_chan, THREAD_UNINT);
			if (want) {
				gic_v3_spi_unmask(USB_INTID);
			}
		}
		if (ring) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* ---- /dev/hakios-usb ---- */

static int
usb_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	int error = 0;

	lck_mtx_lock(&usb_lock);
	if (opened) {
		error = EBUSY;
	} else {
		opened = true;
		attached = false;
	}
	lck_mtx_unlock(&usb_lock);
	return error;
}

static int
usb_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&usb_lock);
	opened = attached = false;
	lck_mtx_unlock(&usb_lock);
	wake();
	return 0;
}

static int
usb_ioctl(__unused dev_t dev, u_long what, caddr_t data, __unused int flags, __unused struct proc *p)
{
	if (what != HAKIOS_USB_ATTACH) {
		return ENOTTY;
	}
	lck_mtx_lock(&usb_lock);
	memcpy(&identity, data, sizeof(identity));
	identity.maker[63] = identity.name[63] = identity.serial[63] = 0;
	attached = true;
	lck_mtx_unlock(&usb_lock);
	wake();
	return 0;
}

static int
usb_state(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char text[600];

	snprintf(text, sizeof(text), "%s; %s; %s, port %s, %s, %s (%u), started %u times, hosts %u, %llu bytes in, %llu out", found[0] ? found :
	    "off (boot-arg usb_device)", phy_was[0] ? phy_was : "PHY not looked at", opened ? "open" : "not open", hakios_pm6150_port_in_use() ? "in use" : "free",
	    running ? "running" : "stopped", chosen == 0 ? "not configured" : suspended ? "configured by a computer that sleeps" : "configured by a computer", chosen, starts, host_count, bytes_in,
	    bytes_out);
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_DECL(_kern_hakios);

/*
 * No sleep while a computer uses the port: it is charging then, and the system's sleep stops the controller's thread, so
 * that a sync, a debugger or the hotspot over the cable would hang (12-24: the PC saw the phone, nothing answered).
 */
static uint32_t usb_awake = 1;
SYSCTL_UINT(_kern_hakios, OID_AUTO, usb_awake, CTLFLAG_RW | CTLFLAG_LOCKED, &usb_awake, 0,
    "1: no system sleep while a computer uses the USB port; 0: it sleeps on the cable too (for tests)");
extern void hakios_stay_awake_add(bool (*reason)(void));        /* battery.c */
static bool
usb_in_use(void)
{
	return usb_awake != 0 && chosen != 0 && !suspended;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, usb, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, usb_state, "A", "the USB port as a device");

static const struct cdevsw usb_cdevsw = {
	.d_open = usb_open, .d_close = usb_close, .d_read = eno_rdwrt, .d_write = eno_rdwrt,
	.d_ioctl = usb_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static thread_call_t usb_call;

static void
usb_go(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint32_t steps = 0;
	thread_t thread;
	int major;

	if (!hakios_board_has(HAKIOS_HAS_WIFI_WCN3990) ||       /* the Pixel 4a (the SM7150 board) only */
	    !PE_parse_boot_argn("usb_device", &steps, sizeof(steps)) || steps == 0) {
		return;
	}
	if (!powered(true)) {
		say("usb: the controller has no power or no clock: left alone\n");
		strlcpy(found, "no power or no clock: left alone", sizeof(found));
		return;
	}
	dwc = ml_io_map(DWC3_PA, DWC3_SIZE);
	scratch = ml_io_map(DWC3_PA + (QSCRATCH_HS_PHY_CTRL & ~0x3fffu), 0x4000);
	if (dwc == 0 || scratch == 0) {
		return;
	}
	scratch += QSCRATCH_HS_PHY_CTRL & 0x3fffu;
	snprintf(found, sizeof(found), "DWC3 %#x, GCTL %#x, PHY %#x, DCFG %#x, DCTL %#x, DSTS %#x, session %#x, fifos %#x %#x %#x", rd(GSNPSID), rd(GCTL),
	    rd(GUSB2PHYCFG), rd(DCFG), rd(DCTL), rd(DSTS), *(volatile uint32_t *)scratch, rd(GTXFIFOSIZ(1)), rd(GTXFIFOSIZ(2)), rd(GTXFIFOSIZ(3)));
	say("usb: %s\n", found);
	if (steps < 2) {
		return;
	}
	if (kmem_alloc_contig(kernel_map, &memory, M_SIZE, PAGE_MASK, 0, 0, KMA_DATA | KMA_ZERO | KMA_PERMANENT,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("usb: no memory\n");
		return;
	}
	memory_pa = kvtophys(memory);
	interrupts = gic_v3_spi_attach(USB_INTID, false, usb_interrupt, NULL) == KERN_SUCCESS;
	if (interrupts) {
		gic_v3_spi_mask(USB_INTID);             /* (open only while the thread waits) */
	}
	major = cdevsw_add(-1, &usb_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "hakios-usb") == NULL ||
	    kernel_thread_start(usb_thread, NULL, &thread) != KERN_SUCCESS) {
		say("usb: /dev/hakios-usb cannot be made\n");
		return;
	}
	hakios_stay_awake_add(usb_in_use);
	thread_set_thread_name(thread, "hakios-usb");
	thread_deallocate(thread);
	say("usb: /dev/hakios-usb is there (%s)\n", interrupts ? "by interrupts" : "looked at each ms");
}

__startup_func
static void
hakios_usb_sm7150_init(void)
{
	uint64_t deadline;

	usb_call = thread_call_allocate(usb_go, NULL);
	clock_interval_to_deadline(3, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(usb_call, deadline);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hakios_usb_sm7150_init);
