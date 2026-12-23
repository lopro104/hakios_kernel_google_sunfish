/*
 * The Wi-Fi chip as an access point (Personal Hotspot), a part of sm7150_mpss.c: vdev 1 beside the station's vdev 0. One or the
 * other: the service thread leaves its network before it comes here, as an iPhone does.
 *
 * What the WCN3990's firmware wants was found by the Pixel 5 port (see wlan_ap_frames.h; their notes "TEL-08"): the vdev is made
 * once and kept (deleted and made again it stops the firmware), a client's peer is made at its authentication and set up only
 * after HTT's PEER_MAP, and gets only rates that exist.
 *
 * Only the service thread sends. What comes in while it does is kept (ap_frame_in, ap.gone) and looked at by ap_step(): the radio
 * is read inside of every command sent.
 */
#define AP_VDEV                 1u
#define AP_CLIENTS              8u
#define AP_INBOX                16u

struct ap_peer {
	bool used, peer, mapped, joined, answer, gone;
	uint16_t id;
	uint64_t seen;                          /* us */
	struct ap_client says;
};

static struct {
	bool active, up, started, stopped;
	uint32_t status;
	struct ap_config config;
	struct ap_peer clients[AP_CLIENTS];
	uint16_t seq, in_len[AP_INBOX];
	uint8_t in[AP_INBOX][AP_FRAME_MAX];
	unsigned in_head, in_count;
	uint32_t seen, lost, sent, unsent, joins;       /* frames of clients, those no room was for, answers; associations */
} ap;

static struct ap_config g_ap_config;            /* what the next start takes; written before g_ap_want is set */
static volatile uint32_t g_ap_want;
static volatile uint64_t g_ap_until;            /* us, a trial's end; 0: until it is told to stop */
static int g_ap_error;

static struct ap_peer *
ap_client(const uint8_t mac[6])
{
	for (unsigned k = 0; k < AP_CLIENTS; k++) {
		if (ap.clients[k].used && memcmp(ap.clients[k].says.mac, mac, 6) == 0) {
			return &ap.clients[k];
		}
	}
	return NULL;
}

/* ---- what the radio says, while it is read: only kept ---- */

static bool
ap_frame_in(const uint8_t *f, uint32_t len)
{
	const uint8_t type = f[0];
	const bool to_us = len >= 24 && memcmp(f + 4, ap.config.mac, 6) == 0;

	if (len < 24 || !(to_us || (type == AP_FC_PROBE_REQ && (f[4] & 1)))) {
		return false;
	}
	if (type != AP_FC_PROBE_REQ && type != AP_FC_AUTH && type != AP_FC_ASSOC_REQ && type != AP_FC_REASSOC_REQ && type != AP_FC_DEAUTH &&
	    type != AP_FC_DISASSOC) {
		return true;
	}
	ap.seen++;
	/* (a street full of phones looking for networks must not keep one out that joins: probes only half of the room) */
	if (len > AP_FRAME_MAX || ap.in_count >= (type == AP_FC_PROBE_REQ ? AP_INBOX / 2 : AP_INBOX)) {
		ap.lost++;
		return true;
	}
	const unsigned at = (ap.in_head + ap.in_count++) % AP_INBOX;

	memcpy(ap.in[at], f, len);
	ap.in_len[at] = (uint16_t)len;
	return true;
}

static bool
ap_wmi_event(uint32_t event, const uint8_t *t, uint32_t len)
{
	uint32_t v[4] = { 0 };
	struct ap_peer *p;

	if (len > 4) {
		memcpy(v, t + 4, MIN(len - 4, (uint32_t)sizeof(v)));
	}
	switch (event) {
	case 0x5001:                                    /* VDEV_START_RESP {vdev, requestor, type, status} */
		if (v[0] == AP_VDEV) {
			ap.status = v[3];
			ap.started = true;
		}
		return true;
	case 0x5002:                                    /* VDEV_STOPPED {vdev} */
		if (v[0] == AP_VDEV) {
			ap.stopped = true;
		}
		return true;
	case 0x6001:                                    /* PEER_STA_KICKOUT {MAC}: a client that no longer answers */
		if ((p = ap_client((const uint8_t *)v)) != NULL) {
			p->gone = true;
		}
		return true;
	case 0x7006:                                    /* how a management frame went out; keys in; a peer set up; TX paused */
	case 0x7007:
	case 0x5003:
	case 0x6006:
	case 0x4005:
		return true;
	default:
		return false;
	}
}

/* HTT PEER_MAP {vdev, peer id, MAC}; the rest is as for the station */
static bool
ap_htt(const uint8_t *pl, uint32_t plen)
{
	struct ap_peer *p;

	if (pl[0] != 0x03 || plen < 10) {
		return false;
	}
	if (pl[1] == AP_VDEV && (p = ap_client(pl + 4)) != NULL) {
		memcpy(&p->id, pl + 2, 2);
		p->mapped = true;
	}
	return true;
}

/* ---- commands ---- */

static bool
ap_vdev_param(uint32_t param, uint32_t value)
{
	uint32_t v[3] = { AP_VDEV, param, value };
	uint8_t c[32];

	return wp_wmi("ap vdev param", c, wp_cmd(c, 0x5008, 95, v, 12));
}

static bool
ap_vdev_command(const char *what, uint32_t command, uint16_t tag)
{
	uint32_t v[1] = { AP_VDEV };
	uint8_t c[16];

	return wp_wmi(what, c, wp_cmd(c, command, tag, v, 4));
}

static bool
ap_peer_command(const char *what, uint32_t command, uint16_t tag, const uint8_t mac[6], uint32_t last, uint16_t size)
{
	uint32_t v[4] = { AP_VDEV, 0, 0, last };
	uint8_t c[32];

	memcpy(&v[1], mac, 6);
	return wp_wmi(what, c, wp_cmd(c, command, tag, v, size));
}

/* A management frame; its sequence number is given here. */
static bool
ap_send(uint8_t *f, uint32_t len)
{
	const uint16_t sc = (uint16_t)(ap.seq++ << 4);
	bool ok = false;

	if (len == 0) {
		ap.unsent++;
		return false;
	}
	memcpy(f + 22, &sc, 2);
	if (jn.svc_mgmt_wmi) {
		const unsigned slot = jn.mgmt_slot++ % 8u;
		uint8_t *buf = wp.pool + JN_MGMT_OFF + slot * 1024u;
		const uint64_t pa = wp.pa + JN_MGMT_OFF + slot * 1024u;
		const uint32_t blen = (uint32_t)((MIN(len, 64u) + 3) & ~3u);
		uint32_t m[7] = { AP_VDEV, slot, 0, (uint32_t)pa, (uint32_t)(pa >> 32), len, blen };
		uint8_t c[8 + 28 + 4 + 64];
		uint32_t n;

		memset(buf, 0, blen);
		memcpy(buf, f, len);
		wp_sync(buf, MAX(len, blen));
		n = wp_cmd(c, 0x7008, 422, m, 28);
		wp_tlv(c, &n, 17, buf, (uint16_t)blen);
		ok = wp_wmi("ap frame", c, n);
	}
	ap.sent += ok;
	ap.unsent += !ok;
	return ok;
}

/* The beacon and the probe response, which the firmware sends by itself. */
static bool
ap_templates(void)
{
	static const uint8_t all[6] = { 255, 255, 255, 255, 255, 255 };
	uint8_t frame[AP_FRAME_MAX], c[8 + 12 + 4 + 8 + 4 + AP_FRAME_MAX];
	const uint32_t info[2] = { 0, 0 };
	uint32_t tim = 0, n, len;

	memset(frame, 0, sizeof(frame));
	if ((len = ap_beacon(&ap.config, frame, sizeof(frame), true, all, &tim)) == 0) {
		return false;
	}
	{
		uint32_t v[3] = { AP_VDEV, tim, len };

		n = wp_cmd(c, 0x7003, 103, v, 12);
	}
	wp_tlv(c, &n, 105, info, 8);
	wp_tlv(c, &n, 17, frame, (uint16_t)((len + 3) & ~3u));
	if (!wp_wmi("ap beacon", c, n)) {
		return false;
	}
	memset(frame, 0, sizeof(frame));
	if ((len = ap_beacon(&ap.config, frame, sizeof(frame), false, all, NULL)) == 0) {
		return false;
	}
	{
		uint32_t v[2] = { AP_VDEV, len };

		n = wp_cmd(c, 0x7007, 104, v, 8);
	}
	wp_tlv(c, &n, 105, info, 8);
	wp_tlv(c, &n, 17, frame, (uint16_t)((len + 3) & ~3u));
	return wp_wmi("ap probe response", c, n);
}

/* PEER_ASSOC, as ath10k fills it for a client: one stream, 20 MHz */
static bool
ap_peer_assoc(const struct ap_peer *p, uint16_t aid)
{
	const struct ap_client *s = &p->says;
	const bool g2 = ap.config.mhz < 4000;
	uint8_t c[8 + 76 + 4 + 16 + 4 + 8 + 4 + 16], rates[16] = { 0 }, ht[8] = { 0 };
	const uint32_t vht[4] = { 0, 0, 0, 0 };
	uint32_t a[19] = { 0 }, n, n_ht = 0;

	for (unsigned k = 0; k < s->nrates; k++) {
		rates[k] = (uint8_t)(s->rates[k] | (s->rates[k] == 11 ? 0x80 : 0));     /* (as jn_peer_assoc()) */
	}
	memcpy(&a[0], s->mac, 6);
	a[2] = AP_VDEV;
	a[3] = 1;
	a[4] = aid;
	a[5] = 0x1 | (s->wmm ? 0x2 : 0);
	a[6] = ap_capability(&ap.config);
	a[7] = 10;
	a[12] = 1;
	a[14] = g2 ? WPM_11G : WPM_11A;
	if (s->ht && s->wmm) {
		static const uint8_t us[8] = { 0, 1, 1, 1, 2, 4, 8, 16 };

		a[5] |= 0x1000;
		a[8] = s->ht_caps & AP_HT_CAPS;
		a[9] = (1u << (13 + (s->ht_ampdu & 3))) - 1;
		a[10] = us[(s->ht_ampdu >> 2) & 7];
		a[11] = 0x08 | (a[8] & 0x20 ? 0x04 : 0);
		a[14] = g2 ? WPM_11NG_HT20 : WPM_11NA_HT20;
		for (unsigned k = 0; k < 8; k++) {
			if (s->ht_mcs & (1u << k)) {
				ht[n_ht++] = (uint8_t)k;
			}
		}
	}
	a[17] = s->nrates;
	a[18] = n_ht;
	n = wp_cmd(c, 0x6005, 101, a, 76);
	wp_tlv(c, &n, 17, rates, (uint16_t)((s->nrates + 3) & ~3u));
	wp_tlv(c, &n, 17, ht, (uint16_t)((n_ht + 3) & ~3u));
	wp_tlv(c, &n, 102, vht, 16);
	return wp_wmi("ap peer assoc", c, n);
}

/* ---- the clients ---- */

static unsigned
ap_joined(void)
{
	unsigned n = 0;

	for (unsigned k = 0; k < AP_CLIENTS; k++) {
		n += ap.clients[k].used && ap.clients[k].joined;
	}
	return n;
}

static void
ap_client_remove(struct ap_peer *p, const char *why)
{
	if (p->joined) {
		ev("AP: client %u left: %s", (unsigned)(p - ap.clients) + 1, why);
	}
	if (p->peer) {
		(void)ap_peer_command("ap peer delete", 0x6002, 98, p->says.mac, 0, 12);
	}
	memset(p, 0, sizeof(*p));
}

static void
ap_goodbye(const uint8_t mac[6], uint8_t reason)
{
	uint8_t f[26] = { AP_FC_DEAUTH };

	memcpy(f + 4, mac, 6);
	memcpy(f + 10, ap.config.mac, 6);
	memcpy(f + 16, ap.config.mac, 6);
	f[24] = reason;
	(void)ap_send(f, sizeof(f));
}

/* Its peer is known to the firmware: set up, then the answer to its request. */
static void
ap_client_join(struct ap_peer *p)
{
	const uint16_t aid = (uint16_t)(p - ap.clients + 1);
	uint8_t f[AP_FRAME_MAX];
	const bool ok = ap_peer_assoc(p, aid);

	p->answer = false;
	(void)ap_send(f, ap_assoc_response(&ap.config, f, sizeof(f), &p->says, aid, ok ? 0 : 1));
	p->joined = ok;
	ap.joins += ok;
	ev("AP: client %u joined: %u rates, HT %u, WMM %u, RSN %u bytes%s", aid, p->says.nrates, p->says.ht, p->says.wmm, p->says.ie_len, ok ? "" : ": REFUSED");
}

static void
ap_handle(const uint8_t *f, uint32_t len)
{
	const uint8_t *from = f + 10;
	struct ap_peer *p = ap_client(from);
	uint8_t out[AP_FRAME_MAX];

	if (from[0] & 1) {
		return;
	}
	switch (f[0]) {
	case AP_FC_PROBE_REQ:
		if (ap_probe_is_ours(&ap.config, f, len)) {
			(void)ap_send(out, ap_beacon(&ap.config, out, sizeof(out), false, from, NULL));
		}
		break;
	case AP_FC_AUTH: {
		bool ok = len >= 30 && f[24] == 0 && f[25] == 0 && f[26] == 1 && f[27] == 0;    /* open system, its first frame */

		if (ok && p != NULL && p->joined) {
			ap_client_remove(p, "it starts again");
			p = NULL;
		}
		for (unsigned k = 0; ok && p == NULL && k < AP_CLIENTS; k++) {
			if (!ap.clients[k].used) {
				p = &ap.clients[k];
				p->used = true;
				memcpy(p->says.mac, from, 6);
			}
		}
		if (ok && p != NULL && !p->peer) {
			p->peer = ap_peer_command("ap peer create", 0x6001, 97, from, 0, 16);
		}
		if (p != NULL) {
			p->seen = nt_us();
		}
		ok = ok && p != NULL && p->peer;
		memset(out, 0, 30);
		out[0] = AP_FC_AUTH;
		memcpy(out + 4, from, 6);
		memcpy(out + 10, ap.config.mac, 6);
		memcpy(out + 16, ap.config.mac, 6);
		out[26] = 2;
		out[28] = ok ? 0 : 17;                  /* (17: no room for another) */
		(void)ap_send(out, 30);
		break;
	}
	case AP_FC_ASSOC_REQ:
	case AP_FC_REASSOC_REQ: {
		struct ap_client says;

		if (p == NULL || !p->peer) {
			ap_goodbye(from, 6);            /* not authenticated: it starts over */
			break;
		}
		if (p->joined || !ap_read_request(&ap.config, f, len, &says)) {
			break;                          /* (its request once more: answered already) */
		}
		p->says = says;
		p->answer = true;
		p->seen = nt_us();
		break;
	}
	case AP_FC_DEAUTH:
	case AP_FC_DISASSOC:
		if (p != NULL) {
			ap_client_remove(p, "its goodbye");
		}
		break;
	}
}

static void
ap_step(void)
{
	const uint64_t now = nt_us();

	while (ap.in_count != 0 && !wlan_gone()) {
		uint8_t f[AP_FRAME_MAX];
		const uint32_t len = ap.in_len[ap.in_head];

		memcpy(f, ap.in[ap.in_head], len);      /* (its place is free again before the answer is sent, which reads the radio) */
		ap.in_head = (ap.in_head + 1) % AP_INBOX;
		ap.in_count--;
		ap_handle(f, len);
	}
	for (unsigned k = 0; k < AP_CLIENTS; k++) {
		struct ap_peer *p = &ap.clients[k];

		if (!p->used) {
			continue;
		}
		if (p->gone) {
			ap_client_remove(p, "it no longer answers");
		} else if (p->answer && p->mapped) {
			ap_client_join(p);
		} else if (!p->joined && now > p->seen + 5000000) {
			ap_client_remove(p, "it never joined");
		}
	}
}

/* ---- start and stop ---- */

static bool
ap_wait(bool *flag, unsigned ms)
{
	for (unsigned t = 0; t < ms && !*flag && !wlan_gone(); t += 5) {
		wp_poll();
		sleep_ms(5);
	}
	return *flag;
}

static bool
ap_start(void)
{
	const bool g2 = ap.config.mhz < 4000;
	uint8_t c[128];
	uint32_t n;

	if (!wp.scan_setup) {
		wp_scan();                              /* (the channel list and the radio's parameters go before the first scan) */
	}
	if (!wp.scan_setup) {
		return false;
	}
	if (!wp.ap_vdev) {
		uint32_t v[5] = { AP_VDEV, 1, 0, 0, 0 };        /* VDEV_CREATE: an access point */

		memcpy(&v[3], ap.config.mac, 6);
		if (!wp_wmi("ap vdev create", c, wp_cmd(c, 0x5001, 86, v, 20)) || !ap_vdev_param(0x30, 1) /* native wifi frames */ ||
		    !ap_vdev_param(0x22, 1) /* one stream */ ||
		    !ap_peer_command("ap self peer", 0x6001, 97, ap.config.mac, 1, 16)) {
			return false;
		}
		wp.ap_vdev = true;
	}
	{
		uint32_t v[18] = { AP_VDEV, 0, 100, 1, ap.config.hidden, ap.config.ssid_len };
		uint32_t ch[6] = { ap.config.mhz, ap.config.mhz, 0, g2 ? WPM_11NG_HT20 : WPM_11NA_HT20, (40u << 8) | (40u << 16), 40u << 8 };

		memcpy(&v[6], ap.config.ssid, ap.config.ssid_len);
		n = wp_cmd(c, 0x5003, 88, v, 72);
		wp_tlv(c, &n, 80, ch, 24);
		wp_tlv(c, &n, 18, NULL, 0);
	}
	ap.started = false;
	if (!wp_wmi("ap vdev start", c, n)) {
		return false;
	}
	if (!ap_wait(&ap.started, 3000) || ap.status != 0) {
		ev("AP: the firmware %s (status %u)", ap.started ? "refuses to start" : "does not answer the start", ap.status);
		return false;
	}
	(void)ap_vdev_param(0x14, 1);                   /* WMM */
	if (!ap_templates()) {
		return false;
	}
	{
		uint32_t v[4] = { AP_VDEV, 0, 0, 0 };

		memcpy(&v[2], ap.config.mac, 6);
		ap.up = wp_wmi("ap vdev up", c, wp_cmd(c, 0x5005, 92, v, 16));
	}
	return ap.up;
}

static void
ap_stop(void)
{
	for (unsigned k = 0; k < AP_CLIENTS; k++) {
		if (ap.clients[k].used) {
			ap_goodbye(ap.clients[k].says.mac, 3);
			ap_client_remove(&ap.clients[k], "the hotspot is off");
		}
	}
	if (ap.up) {
		(void)ap_vdev_command("ap vdev down", 0x5007, 94);
	}
	if (ap.started) {
		ap.stopped = false;
		(void)ap_vdev_command("ap vdev stop", 0x5006, 93);
		if (!ap_wait(&ap.stopped, 2000)) {
			ev("AP: no VDEV_STOPPED");
		}
	}
	ap.up = false;
}

/* The service thread, with no network joined (jn is empty): an access point until it is not wanted any more. */
static void
wlan_ap_run(void)
{
	memset(&ap, 0, sizeof(ap));
	ap.config = g_ap_config;
	memset(jn.txfree, 1, sizeof(jn.txfree));
	jn.svc_mgmt_wmi = wp_svc_on(76);
	jn.eapol_msdu = -1;
	ap.active = true;
	if (ap_start()) {
		g_ap_error = 0;
		ev("AP: on, %u MHz", ap.config.mhz);
		while (g_ap_want && !wlan_gone() && g_a80211_power != 0 && (g_ap_until == 0 || nt_us() < g_ap_until)) {
			const uint32_t before = wp_rx_seen;

			wp_poll();
			ap_step();
			sleep_ms(wp_rx_seen != before ? 1 : 5);
		}
	} else {
		g_ap_error = EIO;
	}
	g_ap_want = 0;
	if (!wlan_gone()) {
		ap_stop();
	}
	ev("AP: off; %u frames of clients (%u lost), %u answers (%u not sent), %u joins", ap.seen, ap.lost, ap.sent, ap.unsent, ap.joins);
	ap.active = false;
	memset(&jn, 0, sizeof(jn));
}

/*
 * kern.hakios.wlan_ap_trial = CHANNEL: the network "hakios-test" for two minutes, locked, and nobody there to check a password:
 * to see that it is heard. 0 ends it. Read: what the access point does.
 */
static int
sysctl_wlan_ap_trial SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	char text[200];
	char asked[8] = "";
	int channel = 0, error;

	if (req->newptr == USER_ADDR_NULL) {
		snprintf(text, sizeof(text), "%s, channel %u, %u MHz, %u clients; %u frames in (%u lost), %u out (%u not), %u joins; error %d", ap.up ? "on" : "off",
		    ap.config.channel, ap.config.mhz, ap_joined(), ap.seen, ap.lost, ap.sent, ap.unsent, ap.joins, g_ap_error);
		return SYSCTL_OUT(req, text, strlen(text) + 1);
	}
	if (req->newlen == 0 || req->newlen >= sizeof(asked) || (error = SYSCTL_IN(req, asked, req->newlen)) != 0) {
		return EINVAL;
	}
	for (const char *d = asked; *d >= '0' && *d <= '9'; d++) {
		channel = channel * 10 + (*d - '0');
	}
	if (channel == 0) {
		g_ap_want = 0;
		return 0;
	}
	if (g_ap_want || !((channel >= 1 && channel <= 11) || channel == 36 || channel == 40 || channel == 44 || channel == 48)) {
		return EINVAL;
	}
	memset(&g_ap_config, 0, sizeof(g_ap_config));
	memcpy(g_ap_config.ssid, "hakios-test", 11);
	g_ap_config.ssid_len = 11;
	g_ap_config.rsn = true;
	g_ap_config.channel = (uint8_t)channel;
	g_ap_config.mhz = (uint16_t)(channel <= 11 ? 2407 + 5 * channel : 5000 + 5 * channel);
	memcpy(g_ap_config.mac, wp_mac, 6);
	g_ap_config.mac[0] |= 2;
	g_ap_config.mac[5] ^= 1;
	g_ap_until = nt_us() + 120ull * 1000000;
	__builtin_arm_dmb(11);
	g_ap_want = 1;
	return 0;
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, wlan_ap_trial, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_wlan_ap_trial, "A",
    "the phone as an access point: a channel starts a trial of two minutes, 0 ends it");
