/*
 * The application processor's end of the IPA on the Pixel 4a: the packets behind the bridge's pdp_ip interfaces.
 *
 * The IPA v4.2 code itself is ipa_v42_*.c (the SC7180's, the same IPA: endpoints, channels and resources were compared with
 * the 4a's own kernel, msm-4.14 ipa_utils.c [IPA_4_2]). What differs here from the machine it was written for:
 *   - TrustZone loads the IPA's firmware, not the modem, so all of the setup is done before the modem starts, as Android's
 *     ipa3_post_init does: sm7150_ipa_setup(), from mpss_start() once ipa_fws runs.
 *   - The hypervisor refuses the SMMU's bypass: the IPA's stream (0x520, ipa_smmu_ap) gets a translating bank that shows it
 *     one block of memory, the loader's (write-combined, below 4 GiB), at IPA_IOVA. Every address given to the IPA is in it.
 *   - The modem's own channels and the QMI handshake stay in sm7150_mpss.c.
 *   - The modem may crash and start again: sm7150_ipa_modem_gone() stops the two modem endpoints and empties the tables,
 *     and the next handshake opens them anew. The command and LAN endpoints are ours alone and stay up.
 * Everything here runs on the modem's service thread (one owner, no lock); a failure is said and leaves Wi-Fi alone.
 * boot-arg modem_data=1 (off by default while it is new).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <machine/machine_routines.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include "sm7150_ipa.h"
#include "log.h"              /* hakios_say(): to the loader's log as well, read while the phone runs */
#define printf  hakios_say                      /* the loader's log over USB too */
#include "ipa_v42_cmd.c"
#include "ipa_v42_rx.c"
#include "ipa_v42_modem.c"
#define rd      gsi_reg_rd
#define wr      gsi_reg_wr
#include "ipa_v42_gsi.c"
#undef rd
#undef wr
#undef CH
#define rd      ipa_reg_rd
#define wr      ipa_reg_wr
#include "ipa_v42_config.c"
#undef rd
#undef wr

extern uint64_t hakios_lowdma_take(size_t bytes, uint8_t **virt);      /* MiniIOSurface.cpp: below 4 GiB, write-combined */
extern int hakios_sm7150_smmu_pages_masked(const uint32_t *sids, const uint32_t *masks, unsigned n, uint64_t iova, uint64_t pa,
    uint32_t pages);                                                    /* sm7150_mpss.c */

#define IPA_AP_STREAM   0x520u                  /* sdmmagpie.dtsi ipa_smmu_ap */
#define IPA_IOVA        0x20000000u             /* its qcom,iova-mapping starts here */
#define POOL_LAN_RX     0x000000u
#define   LAN_RX_BYTES  0x080000u               /* 64 buffers */
#define POOL_MODEM_RX   0x080000u
#define   MODEM_RX_BYTES 0x100000u              /* 128 buffers */
#define POOL_MODEM_TX   0x180000u
#define   MODEM_TX_BYTES 0x080000u              /* 256 packets */
#define POOL_RINGS      0x200000u               /* 64 KiB aligned */
#define   RING_BYTES    0x00c000u
#define POOL_COMMANDS   0x20c000u
#define   COMMAND_BYTES 0x004000u
#define POOL_ZERO       0x210000u               /* CIP_MEM_MAX */
#define POOL_BYTES      0x214000u

static enum { DATA_OFF, DATA_FAILED, DATA_SET_UP, DATA_OPEN } g_data;
static uint8_t *g_pool;
static struct coachz_ipa g_ipa;
static struct coachz_gsi g_gsi;
static struct coachz_ipa_cmd g_cmd;
static struct coachz_ipa_rx g_lan_rx, g_modem_rx;
static struct coachz_ipa_modem g_modem;
static void (*g_receiver)(uint32_t mux, const uint8_t *ip, uint32_t length, uint32_t ip_version);

static int
fail(const char *what, int error)
{
	printf("ipa data: %s (%d): no mobile data this boot, the rest goes on\n", what, error);
	g_data = DATA_FAILED;
	return error;
}

/* Once a boot, with the IPA's clock on and its firmware running, before the modem's channels and the modem. */
int
sm7150_ipa_setup(void)
{
	const uint32_t stream = IPA_AP_STREAM, mask = 0;
	uint32_t enable = 0;
	uint64_t pa;
	int error;

	if (g_data != DATA_OFF || !PE_parse_boot_argn("modem_data", &enable, sizeof(enable)) || enable == 0) {
		return 0;
	}
	pa = hakios_lowdma_take(POOL_BYTES, &g_pool);
	if (pa == 0 || g_pool == NULL) {
		return fail("no memory below 4 GiB", ENOMEM);
	}
	__builtin_memset(g_pool + POOL_RINGS, 0, POOL_BYTES - POOL_RINGS);
	if (hakios_sm7150_smmu_pages_masked(&stream, &mask, 1, IPA_IOVA, pa, POOL_BYTES >> 12) < 0) {
		return fail("the SMMU does not take the IPA's stream", EIO);
	}
	if ((error = coachz_ipa_config(&g_ipa, g_pool + POOL_ZERO, IPA_IOVA + POOL_ZERO, NULL)) != 0) {
		return fail("the IPA's configuration", error);
	}
	if ((error = coachz_gsi_init(&g_gsi, g_ipa.gsi, g_pool + POOL_RINGS, IPA_IOVA + POOL_RINGS, RING_BYTES)) != 0) {
		return fail("the GSI's rings", error);
	}
	g_gsi.t.modem_channels = 0;             /* sm7150_mpss.c's ipa_gsi_modem_channels */
	if ((error = coachz_ipa_cmd_init(&g_cmd, &g_ipa, &g_gsi, g_pool + POOL_COMMANDS, IPA_IOVA + POOL_COMMANDS, COMMAND_BYTES)) != 0 ||
	    (error = coachz_ipa_rx_init(&g_lan_rx, &g_ipa, &g_gsi, CIPA_EP_AP_LAN_RX, g_pool + POOL_LAN_RX, IPA_IOVA + POOL_LAN_RX,
	    LAN_RX_BYTES)) != 0) {
		return fail("the command and LAN endpoints", error);
	}
	if ((error = coachz_gsi_setup(&g_gsi)) != 0) {
		return fail("the GSI's channels", error);
	}
	if ((error = coachz_ipa_setup_commands(&g_cmd)) != 0) {
		return fail("the IPA's tables", error);
	}
	if ((error = coachz_ipa_setup_lan_rx(&g_lan_rx)) != 0) {
		return fail("the LAN endpoint", error);
	}
	g_data = DATA_SET_UP;
	printf("ipa data: set up, waiting for the modem\n");
	return 0;
}

static void
deliver(void *context, uint32_t mux, const uint8_t *ip, uint32_t length, uint32_t ip_version)
{
#pragma unused(context)
	if (g_receiver != NULL) {
		g_receiver(mux, ip, length, ip_version);
	}
}

/* The IPA's QMI handshake with the modem is complete. */
void
sm7150_ipa_modem_ready(void)
{
	int error;

	if (g_data != DATA_SET_UP) {
		return;
	}
	if ((error = coachz_ipa_rx_init(&g_modem_rx, &g_ipa, &g_gsi, CIPA_EP_AP_MODEM_RX, g_pool + POOL_MODEM_RX,
	    IPA_IOVA + POOL_MODEM_RX, MODEM_RX_BYTES)) != 0 ||
	    (error = coachz_ipa_modem_init(&g_modem, &g_ipa, &g_gsi, &g_modem_rx, g_pool + POOL_MODEM_TX, IPA_IOVA + POOL_MODEM_TX,
	    MODEM_TX_BYTES)) != 0 || (error = coachz_ipa_modem_start(&g_modem)) != 0 ||
	    (error = coachz_ipa_modem_open(&g_modem)) != 0) {
		(void)fail("the modem's endpoints", error);
		return;
	}
	for (uint32_t mux = 1; mux <= 5; mux++) {       /* pdp_ip0 to pdp_ip3, and the IMS link (coachz_bb_ims.h) */
		(void)coachz_ipa_modem_mux_add(&g_modem, mux);
	}
	g_modem.mux_deliver = deliver;
	g_data = DATA_OPEN;
	printf("ipa data: open\n");
}

/* The modem crashed: its endpoints stopped and emptied, the tables without its rules. Before its channels are halted. */
void
sm7150_ipa_modem_gone(void)
{
	int tx, rx, tables;

	if (g_data != DATA_SET_UP && g_data != DATA_OPEN) {
		return;
	}
	if (g_data == DATA_OPEN) {
		coachz_ipa_suspend_enable(&g_ipa, g_modem_rx.e->endpoint, 0);
		rx = coachz_gsi_channel_stop(&g_gsi, g_modem_rx.channel);
		tx = coachz_gsi_channel_stop(&g_gsi, g_modem.tx_channel);
		if (rx != 0 || tx != 0) {
			(void)fail("the modem's endpoints do not stop", rx != 0 ? rx : tx);
			return;
		}
		/* what the event rings still hold is of the old run: passed over */
		for (unsigned i = 0; i < 2; i++) {
			uint32_t ring = i == 0 ? g_modem_rx.evt_ring : g_modem.tx_evt_ring;
			uint32_t channel = i == 0 ? g_modem_rx.channel : g_modem.tx_channel, count = g_gsi.t.ch[channel].event_count;
			uint32_t at = (gsi_rd(&g_gsi, CGSI_EV_CH_E_CNTXT_4 + ring * CGSI_EV_CH_E_CNTXT_4_STRIDE) -
			    (uint32_t)(g_gsi.ring_phys + g_gsi.place.evt_offset[ring])) / CGS_ELEMENT;
			uint32_t old = g_gsi.evt_index[ring];

			if (at < count && at != old % count) {
				coachz_gsi_evt_ring_doorbell(&g_gsi, ring, old + (at - old % count + count) % count);
			}
		}
	}
	tables = coachz_ipa_rearm(&g_cmd);
	if (tables != 0) {
		(void)fail("the IPA's tables after the modem's crash", tables);
		return;
	}
	g_data = DATA_SET_UP;
	printf("ipa data: the modem is gone: endpoints stopped, tables emptied\n");
}

static bool
events(uint32_t channel)
{
	const struct cgs_channel *c = &g_gsi.t.ch[channel];
	uint32_t at = (gsi_rd(&g_gsi, CGSI_EV_CH_E_CNTXT_4 + c->evt_ring * CGSI_EV_CH_E_CNTXT_4_STRIDE) -
	    (uint32_t)(g_gsi.ring_phys + g_gsi.place.evt_offset[c->evt_ring])) / CGS_ELEMENT;

	return (g_gsi.ieob_pending & (1u << c->evt_ring)) != 0 || at != g_gsi.evt_index[c->evt_ring] % c->event_count;
}

/*
 * The GSI's interrupt (sdmmagpie.dtsi gsi-irq: GIC_SPI 432, level): completions of either direction. The handler only masks it and
 * wakes the service thread, which clears the causes in sm7150_ipa_poll() and unmasks it in sm7150_ipa_wait(). Not attached, the
 * 50 ms tick looks, as it did before.
 */
#define GSI_INTID       (32 + 432)
extern void gic_v3_spi_wakes(uint32_t intid, bool (*wants)(void));
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
static int g_gsi_irq;                   /* 0 not tried, 1 attached, -1 could not be */
static volatile uint32_t g_gsi_rung;    /* masked by the handler, not unmasked since */
static uint64_t g_gsi_rings;

static void
gsi_ring(void *context __unused, uint32_t intid)
{
	gic_v3_spi_mask(intid);
	g_gsi_rung = 1;
	g_gsi_rings++;
	sm7150_mpss_wake();
}

void
sm7150_ipa_wait(void)
{
	if (g_data != DATA_SET_UP && g_data != DATA_OPEN) {
		return;
	}
	if (g_gsi_irq == 0) {
		g_gsi_irq = gic_v3_spi_attach(GSI_INTID, false, gsi_ring, NULL) == KERN_SUCCESS ? 1 : -1;
		gic_v3_spi_wakes(GSI_INTID, NULL);            /* (mobile data that arrives wakes the system) */
		printf("ipa data: the GSI's interrupt %u %s\n", GSI_INTID, g_gsi_irq > 0 ? "attached" : "NOT attached: looked at every 50 ms");
	} else if (g_gsi_irq > 0 && g_gsi_rung) {
		g_gsi_rung = 0;
		gic_v3_spi_unmask(GSI_INTID);
	}
}

void
sm7150_ipa_poll(void)
{
	if (g_data != DATA_SET_UP && g_data != DATA_OPEN) {
		return;
	}
	coachz_ipa_interrupt(&g_ipa);
	coachz_gsi_interrupt(&g_gsi);
	if (events(g_lan_rx.channel)) {
		(void)coachz_ipa_rx_poll(&g_lan_rx);
	}
	if (g_data != DATA_OPEN) {
		return;
	}
	if (events(g_modem_rx.channel)) {
		(void)coachz_ipa_rx_poll(&g_modem_rx);
	}
	if (events(g_modem.tx_channel)) {
		(void)coachz_ipa_modem_tx_poll(&g_modem);
	}
}

/* Every 30 s, only once something can have moved. No addresses, only counts. */
void
sm7150_ipa_report(unsigned second)
{
	if (g_data == DATA_OFF) {
		return;
	}
	printf("ipa data: %u s: state %d, LAN rx %llu dropped %llu; modem rx %llu packets %llu dropped %llu, tx %llu dropped %llu busy %llu "
	    "outstanding %u, buffers posted %u, %llu interrupts\n", second, g_data, g_lan_rx.packets, g_lan_rx.dropped, g_modem_rx.packets, g_modem.rx_packets,
	    g_modem.rx_dropped, g_modem.tx_packets, g_modem.tx_dropped, g_modem.tx_busy, g_modem.tx_outstanding, g_modem_rx.outstanding, g_gsi_rings);
}

int
coachz_modem_data_send(uint32_t mux, const uint8_t *ip, uint32_t length)
{
	int result;

	if (g_data != DATA_OPEN) {
		return ENETDOWN;
	}
	result = coachz_ipa_modem_xmit(&g_modem, mux, ip, length);
	return result < 0 ? -result : result;
}

void
coachz_modem_data_receiver(void (*receiver)(uint32_t mux, const uint8_t *ip, uint32_t length, uint32_t ip_version))
{
	g_receiver = receiver;
}
