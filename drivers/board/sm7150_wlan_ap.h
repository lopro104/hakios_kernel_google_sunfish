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
	bool key, open;                         /* its key is in; hostapd lets its data through */
	uint16_t id;
	uint64_t seen, arrives;                 /* us; when iOS is to hear of it, 0: it has */
	struct ap_client says;
};

static struct {
	bool active, up, started, stopped, group_key;
	uint32_t status;
	struct ap_config config;
	struct ap_peer clients[AP_CLIENTS];
	uint16_t seq, in_len[AP_INBOX];
	uint8_t in[AP_INBOX][AP_FRAME_MAX];
	unsigned in_head, in_count;
	uint32_t seen, lost, sent, unsent, joins;       /* frames of clients, those no room was for, answers; associations */
	uint64_t data_in, data_out, data_lost;
} ap;

static struct ap_config g_ap_config;            /* what the next start takes; written before g_ap_want is set */
static volatile uint32_t g_ap_want;
static volatile uint64_t g_ap_until;            /* us, a trial's end; 0: until it is told to stop */
static int g_ap_error;

static unsigned ap_joined(void);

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

/* ---- data ---- */

#define AP_UNIT                 2u              /* net.c's; its name is ap1 */

/* 0 sent, 28 no room now, else the frame is dropped */
static int
ap_tx_eth(const uint8_t *eth, size_t len)
{
	static const uint8_t snap[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
	const bool many = eth[0] & 1, eapol = eth[12] == 0x88 && eth[13] == 0x8e;
	const struct ap_peer *p = many ? NULL : ap_client(eth);
	const uint16_t sc = (uint16_t)(ap.seq++ << 4);
	const size_t n = len - 14 + 32;
	bool secret;
	uint8_t *f;
	int id;

	if (len < 14 || n > 2048 || (many ? ap.config.rsn && !ap.group_key : p == NULL || !p->joined || (!p->open && !eapol))) {
		return 22;
	}
	/* (the handshake's frames go in the clear until there is a key, a later one's under it) */
	secret = ap.config.rsn && (many || p->key);
	if ((id = jn_txid_alloc()) < 0) {
		return 28;
	}
	f = wp.pool + JN_TXFR_OFF + (uint64_t)(unsigned)id * 2048;
	memset(f, 0, 24);
	f[0] = 0x08;
	f[1] = (uint8_t)(0x02 | (secret ? 0x40 : 0));
	memcpy(f + 4, eth, 6);
	memcpy(f + 10, ap.config.mac, 6);
	memcpy(f + 16, eth + 6, 6);
	memcpy(f + 22, &sc, 2);
	memcpy(f + 24, snap, 6);
	memcpy(f + 30, eth + 12, 2);
	memcpy(f + 32, eth + 14, len - 14);
	if (!jn_htt_tx(AP_VDEV, (unsigned)id, (uint16_t)n, false, !secret, !many && p->says.wmm && !eapol ? 0 : 16)) {
		jn_txid_free((unsigned)id);
		return 28;
	}
	ap.data_out++;
	return 0;
}

/* From the receive ring: a client's frame, for iOS or for another client. */
static void
ap_rx_frame(const uint8_t *buf, uint16_t mlen)
{
	uint8_t eth[1600];
	struct ap_peer *p;
	uint32_t attention;
	size_t n;

	memcpy(&attention, buf + 4, 4);
	if (!(attention & (1u << 31)) || (attention & ((1u << 30) | (1u << 29) | (1u << 3) | (1u << 27) | (1u << 17) | (1u << 16))) ||
	    mlen > WP_HTT_BUFSZ - JN_RXDESC || (n = ap_to_ethernet(buf + JN_RXDESC, mlen, ap.config.mac, eth, sizeof(eth))) == 0 ||
	    (p = ap_client(eth + 6)) == NULL || !p->joined) {
		ap.data_lost++;
		return;
	}
	if (!p->open && !(eth[12] == 0x88 && eth[13] == 0x8e)) {
		ap.data_lost++;                         /* (nothing but the handshake before hostapd says so) */
		return;
	}
	p->seen = nt_us();
	ap.data_in++;
	if ((eth[0] & 1) != 0 ? ap_joined() > 1 : ap_client(eth) != NULL) {
		(void)ap_tx_eth(eth, n);
		if ((eth[0] & 1) == 0) {
			return;
		}
	}
	hakios_net_input_unit(AP_UNIT, eth, n);
}

/* ap1 has a frame to send: into the queue en0 has while the radio is a station */
static bool
ap_net_transmit(mbuf_t m, size_t len)
{
	bool ok;

	lck_mtx_lock(ew.lock);
	ok = ap.up && ew.n < EW_TXQ && len <= EW_FRAME_MAX && len >= 14;
	if (ok) {
		const unsigned at = (ew.head + ew.n) % EW_TXQ;

		mbuf_copydata(m, 0, len, ew.txq + (size_t)at * EW_FRAME_MAX);
		ew.txq_len[at] = (uint16_t)len;
		ew.n++;
	}
	lck_mtx_unlock(ew.lock);
	return ok;
}

static void
ap_queue_empty(void)
{
	lck_mtx_lock(ew.lock);
	ew.n = 0;
	lck_mtx_unlock(ew.lock);
}

static bool
ap_tx_pump(void)
{
	bool any = false;

	while (ew.n != 0 && ap_tx_eth(ew.txq + (size_t)ew.head * EW_FRAME_MAX, ew.txq_len[ew.head]) != 28) {
		lck_mtx_lock(ew.lock);
		ew.head = (ew.head + 1) % EW_TXQ;
		ew.n--;
		lck_mtx_unlock(ew.lock);
		any = true;
	}
	return any;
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

/* iOS hears of a client on both: hostapd listens to ap1, wifid to en0 */
static void
ap_tell(uint32_t event, const void *about, size_t size)
{
	wlan_a80211_event("ap1", event, about, size);
	wlan_a80211_event("en0", event, about, size);
}

/* STA_ARRIVE: its address, at 8 how many there are, at 16 its RSNX element or nothing (hostapd compares it with the handshake's) */
static void
ap_client_arrives(struct ap_peer *p)
{
	const uint8_t *rsnx = ap_find_ie(p->says.ie, p->says.ie_len, 244);
	uint8_t about[64] = { 0 };

	p->arrives = 0;
	memcpy(about, p->says.mac, 6);
	about[8] = (uint8_t)ap_joined();
	if (rsnx != NULL && 2u + rsnx[1] <= sizeof(about) - 16) {
		memcpy(about + 16, rsnx, 2u + rsnx[1]);
	}
	ap_tell(12, about, sizeof(about));
}

static void
ap_client_remove(struct ap_peer *p, const char *why)
{
	const bool known = p->joined && p->arrives == 0;
	uint8_t about[16] = { 0 };

	if (p->joined) {
		ev("AP: client %u left: %s", (unsigned)(p - ap.clients) + 1, why);
	}
	memcpy(about, p->says.mac, 6);
	if (p->peer) {
		(void)ap_peer_command("ap peer delete", 0x6002, 98, p->says.mac, 0, 12);
	}
	memset(p, 0, sizeof(*p));
	if (known) {
		about[8] = (uint8_t)ap_joined();
		ap_tell(13, about, sizeof(about));      /* STA_LEAVE */
	}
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
	p->open = ok && !ap.config.rsn;
	/* (25 ms later: hostapd's first frame must not go out before our answer has) */
	p->arrives = ok ? nt_us() + 25000 : 0;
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
		} else if (p->arrives != 0 && now > p->arrives) {
			ap_client_arrives(p);
		} else if (!p->joined && now > p->seen + 5000000) {
			ap_client_remove(p, "it never joined");
		}
	}
}

/* ---- what hostapd asks for: done by the service thread, waited for by the one that asks ---- */

static LCK_GRP_DECLARE(ap_group, "hakios-ap");
static LCK_MTX_DECLARE(ap_lock, &ap_group);

static struct ap_order {
	enum { AP_FREE, AP_ASKED, AP_DOING, AP_DONE } state;
	enum { AP_KEY, AP_OPEN, AP_KICK } what;
	uint8_t mac[6], key[16];
	bool group, on;
	uint32_t index;
	int result;
} ap_order;

static int
ap_do(const struct ap_order *o)
{
	struct ap_peer *p = o->group ? NULL : ap_client(o->mac);

	if (!o->group && p == NULL) {
		return o->what == AP_KEY || (o->what == AP_OPEN && o->on) ? ENOENT : 0;
	}
	switch (o->what) {
	case AP_KEY: {
		uint8_t c[8 + 92 + 4 + 16];
		uint32_t k[23] = { AP_VDEV }, n;

		memcpy(&k[1], o->group ? ap.config.mac : o->mac, 6);
		k[3] = o->index;
		k[4] = o->group;
		k[5] = 4;                               /* AES CCM */
		k[20] = sizeof(o->key);
		n = wp_cmd(c, 0x5009, 96, k, 92);
		wp_tlv(c, &n, 17, o->key, sizeof(o->key));
		const bool ok = wp_wmi("ap key", c, n);

		memset_s(c, sizeof(c), 0, sizeof(c));
		if (ok && o->group) {
			ap.group_key = true;
		} else if (ok) {
			p->key = true;
		}
		ev("AP: %s key %s", o->group ? "the group's" : "a client's", ok ? "in" : "NOT in");
		return ok ? 0 : EIO;
	}
	case AP_OPEN: {
		uint32_t v[5] = { AP_VDEV, 0, 0, 3, o->on };    /* PEER_SET_PARAM: authorize */
		uint8_t c[32];

		memcpy(&v[1], o->mac, 6);
		if (!wp_wmi("ap authorize", c, wp_cmd(c, 0x6004, 100, v, 20))) {
			return EIO;
		}
		p->open = o->on;
		ev("AP: client %u may %s", (unsigned)(p - ap.clients) + 1, o->on ? "pass" : "NOT pass");
		return 0;
	}
	case AP_KICK:
		ap_goodbye(o->mac, (uint8_t)o->index);
		ap_client_remove(p, "hostapd's wish");
		return 0;
	}
	return EINVAL;
}

/* The service thread: an order, if there is one. */
static void
ap_take_order(void)
{
	struct ap_order o;

	if (ap_order.state != AP_ASKED) {
		return;
	}
	lck_mtx_lock(&ap_lock);
	if (ap_order.state != AP_ASKED) {
		lck_mtx_unlock(&ap_lock);
		return;
	}
	ap_order.state = AP_DOING;
	o = ap_order;
	lck_mtx_unlock(&ap_lock);
	o.result = ap.up ? ap_do(&o) : ENXIO;
	memset_s(o.key, sizeof(o.key), 0, sizeof(o.key));
	lck_mtx_lock(&ap_lock);
	ap_order = o;
	ap_order.state = AP_DONE;
	wakeup(&ap_order);
	lck_mtx_unlock(&ap_lock);
}

static int
ap_ask(const struct ap_order *o)
{
	struct timespec wait = { .tv_sec = 3 };
	int error = 0;

	lck_mtx_lock(&ap_lock);
	while (ap_order.state != AP_FREE && error == 0) {
		error = msleep(&ap_order, &ap_lock, PZERO, "hakios_ap", &wait);
	}
	if (error == 0 && !ap.up) {
		error = ENXIO;
	}
	if (error == 0) {
		ap_order = *o;
		ap_order.state = AP_ASKED;
		while (ap_order.state != AP_DONE) {
			if (msleep(&ap_order, &ap_lock, PZERO, "hakios_ap", &wait) != 0 && ap_order.state == AP_ASKED) {
				ap_order.result = ETIMEDOUT;    /* nobody took it */
				break;
			}
		}
		error = ap_order.result;
		memset_s(&ap_order, sizeof(ap_order), 0, sizeof(ap_order));
		wakeup(&ap_order);
	}
	lck_mtx_unlock(&ap_lock);
	return error;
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
	const bool trial = g_ap_until != 0;
	bool was_up;

	memset(&ap, 0, sizeof(ap));
	ap.config = g_ap_config;
	memset(jn.txfree, 1, sizeof(jn.txfree));
	jn.svc_mgmt_wmi = wp_svc_on(76);
	jn.eapol_msdu = -1;
	ap.active = true;
	ap_queue_empty();
	if (ap_start()) {
		unsigned quiet = 0;

		ev("AP: on, %u MHz", ap.config.mhz);
		g_ap_error = 0;
		while (g_ap_want && !wlan_gone() && g_a80211_power != 0 && (!trial || nt_us() < g_ap_until)) {
			const uint32_t before = wp_rx_seen;
			bool any;

			wp_poll();
			ap_step();
			ap_take_order();
			any = ap_tx_pump();
			quiet = any || wp_rx_seen != before || jn.tx_inflight != 0 ? 0 : quiet + 1;
			if (quiet < 20) {
				delay_for_interval(500, 1000);
			} else {
				sleep_ms(5);
			}
		}
	} else {
		g_ap_error = EIO;
	}
	was_up = ap.up;
	if (!wlan_gone()) {
		ap_stop();
	}
	ap.up = false;
	ap_take_order();                                /* (one that came late is answered: it is off) */
	ap_queue_empty();
	ev("AP: off; %u frames of clients (%u lost), %u answers (%u not sent), %u joins; data %llu in, %llu out, %llu lost", ap.seen, ap.lost, ap.sent, ap.unsent,
	    ap.joins, ap.data_in, ap.data_out, ap.data_lost);
	if (was_up && !trial) {
		const uint32_t down[8] = { 1 };

		/* hostapd ends itself at RESET_INTERFACE; wifid hears on en0 that the mode is another */
		hakios_net_link_state_unit(AP_UNIT, false);
		wlan_a80211_event("ap1", 49, NULL, 0);
		wlan_a80211_event("ap1", 4, down, sizeof(down));
		wlan_a80211_event("en0", 8, NULL, 0);
	}
	memset(&jn, 0, sizeof(jn));
	g_ap_want = 0;
	__builtin_arm_dmb(11);
	ap.active = false;
}

/* ---- iOS: wifid on en0, hostapd on ap1 ---- */

extern void HakiosWLANStartVirtual(const char *interface, unsigned unit, const uint8_t *address);
static errno_t ap_ioctl(u_long command, void *data);

static struct hakios_net_link ap_link = {
	.name = "sunfish-hotspot",
	.unit = AP_UNIT,
	.prefix = "ap",
	.number = 1,
	.wireless = true,
	.transmit = ap_net_transmit,
	.wireless_ioctl = ap_ioctl,
};

/* ap1, once: it stays, its link comes and goes */
static void
ap_if_create(void)
{
	static uint32_t made;

	if (!ew.attached || !OSCompareAndSwap(0, 1, &made)) {
		return;
	}
	/* the radio's address, another one of our own making (the bit that says so may be set already) */
	memcpy(ap_link.address, wp_mac, 6);
	ap_link.address[0] |= 2;
	ap_link.address[5] ^= 1;
	if (!hakios_net_attach(&ap_link)) {
		ev("AP: no interface ap1");
		return;
	}
	HakiosWLANStartVirtual("ap1", 1, ap_link.address);
}

/*
 * HOST_AP_MODE's 0x6e8 bytes of iOS 27.3 (IO80211's _startAPMode, read 2026-12-23; iOS 16.7's 0x5dc have other places): 4 flags
 * (0x200 hidden), 8 and 12 the lower and upper authentication (upper & 0x140a: a passphrase), 0x14 channel, 0x18 its flags, 0x1c the
 * name's length, 0x20 the name, 0x44 to 0x8f the key (hostapd gets it another way: not looked at), 0x2dc the length of elements for
 * the beacon, 0x2e0 those.
 */
#define AP_MODE_SIZE            0x6e8u

static int
ap_ask_start(const struct sweet_a80211req *rq)
{
	struct ap_config *c = &g_ap_config;
	uint32_t channel, length, extra;
	uint16_t flags, upper;
	uint8_t *in;
	int error;

	if ((in = kalloc_data(AP_MODE_SIZE, Z_WAITOK | Z_ZERO)) == NULL) {
		return ENOMEM;
	}
	if ((error = copyin((user_addr_t)rq->req_data, in, AP_MODE_SIZE)) == 0) {
		memcpy(&flags, in + 4, 2);
		memcpy(&upper, in + 12, 2);
		memcpy(&channel, in + 0x14, 4);
		memcpy(&length, in + 0x1c, 4);
		memcpy(&extra, in + 0x2dc, 4);
		if (length == 0 || length > 32 || channel == 0 || (channel > 13 && channel < 36) || channel > 165) {
			error = EINVAL;
		}
	}
	if (error == 0) {
		memset(c, 0, sizeof(*c));
		memcpy(c->mac, ap_link.address, 6);
		memcpy(c->ssid, in + 0x20, length);
		c->ssid_len = (uint8_t)length;
		c->hidden = (flags & 0x200) != 0;
		c->rsn = (upper & 0x140a) != 0;
		c->channel = (uint8_t)channel;
		c->mhz = (uint16_t)(channel <= 13 ? 2407 + 5 * channel : 5000 + 5 * channel);
		if (extra <= sizeof(c->extra)) {
			memcpy(c->extra, in + 0x2e0, extra);
			c->extra_len = (uint16_t)extra;
		}
		ev("AP: iOS wants it on channel %u, flags %#x, upper authentication %#x, %u bytes of its own for the beacon", channel, flags, upper, extra);
	}
	memset_s(in, AP_MODE_SIZE, 0, AP_MODE_SIZE);
	kfree_data(in, AP_MODE_SIZE);
	if (error != 0) {
		return error;
	}
	g_ap_until = 0;
	g_ap_error = EINPROGRESS;
	__builtin_arm_dmb(11);
	g_ap_want = 1;
	thread_wakeup(&wlan_kick_chan);
	/* (the network we are on is left first, or a scan ends: some seconds) */
	for (unsigned t = 0; t < 12000 && g_ap_error == EINPROGRESS; t += 20) {
		sleep_ms(20);
	}
	if (g_ap_error != 0) {
		g_ap_want = 0;
		return g_ap_error == EINPROGRESS ? ETIMEDOUT : g_ap_error;
	}
	return 0;
}

static void
ap_ask_stop(void)
{
	g_ap_want = 0;
	for (unsigned t = 0; t < 6000 && ap.active; t += 20) {
		sleep_ms(20);
	}
}

static int
ap_mode_set(const struct sweet_a80211req *rq)
{
	const uint32_t up[8] = { 0 };
	uint8_t about[28] = { 0 };
	int error;

	ap_ask_stop();
	if (rq->req_len < AP_MODE_SIZE) {
		return rq->req_len == 0 || rq->req_val == 0 || rq->req_val == 2 ? 0 : EINVAL;
	}
	ap_if_create();
	if ((error = ap_ask_start(rq)) != 0) {
		return error;
	}
	hakios_net_link_state_unit(AP_UNIT, true);
	memcpy(about, ap.config.mac, 6);
	wlan_a80211_event("ap1", 2, NULL, 0);
	wlan_a80211_event("ap1", 3, about, sizeof(about));
	wlan_a80211_event("ap1", 4, up, sizeof(up));
	wlan_a80211_event("en0", rq->req_type == 24 ? 8 : 30, NULL, 0);         /* MODE_CHANGED / HOST_AP_STARTED: what wifid waits for */
	return 0;
}

static int
ap_out(struct sweet_a80211req *rq, const void *from, size_t size)
{
	return rq->req_data == 0 || rq->req_len < size ? EINVAL : copyout(from, (user_addr_t)rq->req_data, size);
}

/* STATION_LIST: {version, count}, then 16 bytes each: version, address, signal */
static int
ap_station_list(struct sweet_a80211req *rq)
{
	uint8_t out[8 + 16 * AP_CLIENTS] = { 1 };
	uint32_t n = 0;

	for (unsigned k = 0; k < AP_CLIENTS; k++) {
		if (ap.clients[k].used && ap.clients[k].joined) {
			uint8_t *one = out + 8 + 16 * n++;

			one[0] = 1;
			memcpy(one + 4, ap.clients[k].says.mac, 6);
			one[12] = (uint8_t)-50;         /* (not known here) */
			memset(one + 13, 0xff, 3);
		}
	}
	memcpy(out + 4, &n, 4);
	return ap_out(rq, out, MIN(sizeof(out), (size_t)rq->req_len));
}

/* What concerns the hotspot of wifid's requests on en0; false: the station's business. */
static bool
ap_en0_request(bool set, struct sweet_a80211req *rq, int *error)
{
	if (!g_hotspot) {
		return false;
	}
	switch (rq->req_type) {
	case 24:
	case 25:                                        /* HOST_AP_MODE */
		if (!set || (rq->req_len < AP_MODE_SIZE && !ap.active)) {
			return false;                   /* (at its start wifid says "off": as it was) */
		}
		*error = ap_mode_set(rq);
		return true;
	case 15:                                        /* OP_MODE: 8 an access point */
		if (set || !ap.up) {
			return false;
		}
		rq->req_val = 8;
		*error = 0;
		return true;
	case 42:
		if (set) {
			return false;
		}
		*error = ap_station_list(rq);
		return true;
	case 94: {                                      /* VIRTUAL_IF_CREATE: role at 12 (7: an access point), its name goes back at 16 */
		uint8_t v[0x20];
		uint32_t role;

		if (!set || rq->req_len < sizeof(v)) {
			return false;
		}
		if ((*error = copyin((user_addr_t)rq->req_data, v, sizeof(v))) == 0) {
			memcpy(&role, v + 12, 4);
			ev("AP: iOS wants an interface of role %u", role);
			if (role != 7) {
				*error = EOPNOTSUPP;
			} else {
				ap_if_create();
				memcpy(v + 4, ap_link.address, 6);
				memset(v + 16, 0, 16);
				memcpy(v + 16, "ap1", 3);
				*error = copyout(v, (user_addr_t)rq->req_data, sizeof(v));
			}
		}
		return true;
	}
	case 95:                                        /* VIRTUAL_IF_DELETE: ap1 stays */
		if (set) {
			ap_ask_stop();
			*error = 0;
			return true;
		}
		return false;
	}
	return false;
}

/* hostapd's requests, whose sizes are iOS 27.3's as they were 16.7's (its code read 2026-12-23) */
static int
ap_request(bool set, struct sweet_a80211req *rq)
{
	uint8_t b[0x94];
	int error;

	if (set) {
		struct ap_order o = { .result = 0 };
		uint32_t v;

		switch (rq->req_type) {
		case 24:
		case 25:
			return ap_mode_set(rq);
		case 3: {                               /* CIPHER_KEY: 4 length, 8 cipher (5 CCMP), 14 index, 16 key, 0x5c whose */
			uint16_t index;
			uint32_t cipher;

			if (rq->req_len < sizeof(b) || (error = copyin((user_addr_t)rq->req_data, b, sizeof(b))) != 0) {
				return rq->req_len < sizeof(b) ? EINVAL : error;
			}
			memcpy(&v, b + 4, 4);
			memcpy(&cipher, b + 8, 4);
			memcpy(&index, b + 14, 2);
			memcpy(o.mac, b + 0x5c, 6);
			o.group = (o.mac[0] & 1) != 0 || (o.mac[0] | o.mac[1] | o.mac[2] | o.mac[3] | o.mac[4] | o.mac[5]) == 0;
			o.index = index;
			o.what = AP_KEY;
			if (v == sizeof(o.key)) {
				memcpy(o.key, b + 16, sizeof(o.key));
			}
			memset_s(b, sizeof(b), 0, sizeof(b));
			if (v == 0 || cipher == 7 || cipher == 8) {
				return 0;               /* a key taken out (it goes with its client); one for management frames */
			}
			if (v != sizeof(o.key) || index > 3) {
				ev("AP: a key of %u bytes, cipher %u, index %u: refused", v, cipher, index);
				return EINVAL;
			}
			error = ap_ask(&o);
			memset_s(&o, sizeof(o), 0, sizeof(o));
			return error;
		}
		case 74:                                /* STA_AUTHORIZE: 4 whether, 8 whose */
		case 75:                                /* STA_DISASSOCIATE, STA_DEAUTH: 4 the reason, 8 whose */
		case 76:
			if (rq->req_len < 0x10 || (error = copyin((user_addr_t)rq->req_data, b, 0x10)) != 0) {
				return rq->req_len < 0x10 ? EINVAL : error;
			}
			memcpy(&v, b + 4, 4);
			memcpy(o.mac, b + 8, 6);
			o.what = rq->req_type == 74 ? AP_OPEN : AP_KICK;
			o.on = v != 0;
			o.index = v != 0 && v < 100 ? v : 3;
			return ap_ask(&o);
		default:
			return 0;                       /* the name again, RSN_CONF, power, country */
		}
	}
	switch (rq->req_type) {
	case 1:                                         /* SSID */
		if (!ap.up) {
			return ENXIO;
		}
		if (rq->req_data != 0) {
			const uint32_t n = MIN(rq->req_len, (uint32_t)ap.config.ssid_len);

			if ((error = copyout(ap.config.ssid, (user_addr_t)rq->req_data, n)) != 0) {
				return error;
			}
		}
		rq->req_len = ap.config.ssid_len;
		return 0;
	case 9:
		return ap_out(rq, ap_link.address, 6);
	case 15:
		rq->req_val = 8;
		return 0;
	case 13:                                        /* STATE: running, or not */
		rq->req_val = ap.up ? 4 : 0;
		return 0;
	case 26:                                        /* AP_MODE */
		rq->req_val = ap.up ? 2 : 0;
		return 0;
	case 4: {                                       /* CHANNEL */
		const uint32_t out[4] = { 1, 1, ap.config.channel, ew_a80211_chflags(ap.config.mhz) };

		return ap.up ? ap_out(rq, out, sizeof(out)) : ENXIO;
	}
	case 42:
		return ap_station_list(rq);
	case 73: {                                      /* STA_IE_LIST: 4 whose, 12 the length, 16 its RSN element alone */
		struct ap_peer *p;
		const uint8_t *rsn;
		uint32_t n;

		if (rq->req_len < 16 + 257 || (error = copyin((user_addr_t)rq->req_data, b, 16)) != 0) {
			return rq->req_len < 16 + 257 ? EINVAL : error;
		}
		if ((p = ap_client(b + 4)) == NULL || !p->joined) {
			return ENOENT;
		}
		rsn = ap_find_ie(p->says.ie, p->says.ie_len, 48);
		n = rsn != NULL ? 2u + rsn[1] : 0;
		memcpy(b + 12, &n, 4);
		error = copyout(b, (user_addr_t)rq->req_data, 16);
		return error != 0 || n == 0 ? error : copyout(rsn, (user_addr_t)rq->req_data + 16, n);
	}
	case 78:                                        /* KEY_SEQNUM: 0x50 its size, 0x54 the group key's counter: new keys, so 0 */
		if (rq->req_len < sizeof(b) || (error = copyin((user_addr_t)rq->req_data, b, sizeof(b))) != 0) {
			return rq->req_len < sizeof(b) ? EINVAL : error;
		}
		memset(b + 0x50, 0, 12);
		b[0x50] = 8;
		error = copyout(b, (user_addr_t)rq->req_data, sizeof(b));
		memset_s(b, sizeof(b), 0, sizeof(b));
		return error;
	case 96:                                        /* VIRTUAL_IF_ROLE */
		rq->req_val = 7;
		return 0;
	case 97: {                                      /* VIRTUAL_IF_PARENT */
		const char parent[16] = "en0";

		return ap_out(rq, parent, sizeof(parent));
	}
	case 12:                                        /* the radio's own */
	case 19:
	case 27:
	case 43:
	case 44:
	case 51:
	case 207:
	case 254:
		return ew_a80211(false, rq);
	default:
		return EOPNOTSUPP;
	}
}

static errno_t
ap_ioctl(u_long command, void *data)
{
	static uint32_t seen[2][20];
	struct sweet_a80211req *rq = data;
	const bool set = command == SWEET_SIOCSA80211;
	const uint32_t type = rq->req_type;
	int error;

	if (!set && command != SWEET_SIOCGA80211) {
		return EOPNOTSUPP;
	}
	error = rq->req_data == 0 && rq->req_len != 0 ? EINVAL : ap_request(set, rq);
	/* (each kind once; and what fails, some times) */
	if (type < 640 && !(seen[set][type / 32] & (1u << (type % 32)))) {
		seen[set][type / 32] |= 1u << (type % 32);
		ev("AP: ap1 %s %u, %u bytes, value %u: %d", set ? "set" : "get", type, rq->req_len, rq->req_val, error);
	}
	return error;
}

static int
sysctl_wlan_hotspot SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int value = (int)g_hotspot, error = sysctl_handle_int(oidp, &value, 0, req);

	if (error == 0 && req->newptr != USER_ADDR_NULL) {
		g_hotspot = value != 0;
		if (g_hotspot) {
			ap_if_create();
		}
	}
	return error;
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, wlan_hotspot, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_wlan_hotspot, "I",
    "iOS is told that the radio can be an access point (wifid asks once, at its start)");

/*
 * kern.hakios.wlan_ap_trial = CHANNEL: the network "hakios-test" for two minutes, locked, and nobody there to check a password:
 * to see that it is heard. 0 ends it. Read: what the access point does.
 */
static int
sysctl_wlan_ap_trial SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	char text[280];
	char asked[8] = "";
	int channel = 0, error;

	if (req->newptr == USER_ADDR_NULL) {
		snprintf(text, sizeof(text), "%s, channel %u, %u MHz, %u clients; %u frames in (%u lost), %u out (%u not), %u joins; data %llu in, %llu out, %llu lost; error %d", ap.up ? "on" : "off",
		    ap.config.channel, ap.config.mhz, ap_joined(), ap.seen, ap.lost, ap.sent, ap.unsent, ap.joins, ap.data_in, ap.data_out,
		    ap.data_lost, g_ap_error);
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
