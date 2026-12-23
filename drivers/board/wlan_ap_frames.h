/*
 * The frames of an access point (Personal Hotspot): made and read here, nothing else -- no radio, no state -- so that the
 * reading of what strangers send can be tested on a computer (workbench/wlan_ap_frames_test.c).
 *
 * After the Pixel 5 port's SoftAP (DenialOfGravity/ios27-redfin, xnu/src/bsd/dev/sweet_wlan.c, MIT License, Copyright (c) 2026
 * dipa-studio), whose radio is the same WCN3990: the contents of the beacon, and which rates may be handed to the firmware.
 */
#ifndef WLAN_AP_FRAMES_H
#define WLAN_AP_FRAMES_H

#define AP_FC_ASSOC_REQ         0x00
#define AP_FC_ASSOC_RESP        0x10
#define AP_FC_REASSOC_REQ       0x20
#define AP_FC_REASSOC_RESP      0x30
#define AP_FC_PROBE_REQ         0x40
#define AP_FC_PROBE_RESP        0x50
#define AP_FC_BEACON            0x80
#define AP_FC_DISASSOC          0xa0
#define AP_FC_AUTH              0xb0
#define AP_FC_DEAUTH            0xc0

#define AP_FRAME_MAX            512u
#define AP_HT_CAPS              0x002cu         /* 20 MHz, short GI, no spatial multiplexing power save */

struct ap_config {
	uint8_t mac[6], ssid[32], ssid_len, channel;
	bool hidden, rsn;
	uint16_t mhz, extra_len;
	uint8_t extra[256];                     /* the elements iOS adds (Apple's hotspot element) */
};

/* what a client says of itself when it joins */
struct ap_client {
	uint8_t mac[6], rates[16], nrates, ht_ampdu, ht_mcs;
	bool ht, wmm, reassoc;
	uint16_t ht_caps, ie_len;
	uint8_t ie[256];                        /* its RSN element and what else hostapd asks for */
};

static const uint8_t *
ap_find_ie(const uint8_t *ies, size_t len, uint8_t id)
{
	for (size_t o = 0; o + 2 <= len && o + 2 + ies[o + 1] <= len; o += 2u + ies[o + 1]) {
		if (ies[o] == id) {
			return ies + o;
		}
	}
	return NULL;
}

static bool
ap_wants_wmm(const uint8_t *ies, size_t len)
{
	for (size_t o = 0; o + 2 <= len && o + 2 + ies[o + 1] <= len; o += 2u + ies[o + 1]) {
		if (ies[o] == 221 && ies[o + 1] >= 5 && ies[o + 2] == 0x00 && ies[o + 3] == 0x50 && ies[o + 4] == 0xf2 && ies[o + 5] == 2) {
			return true;
		}
	}
	return false;
}

struct ap_out {
	uint8_t *at, *end;
	bool full;
};

static void
ap_put(struct ap_out *o, const void *bytes, size_t n)
{
	if ((size_t)(o->end - o->at) < n) {
		o->full = true;
		return;
	}
	memcpy(o->at, bytes, n);
	o->at += n;
}

static void
ap_put_header(struct ap_out *o, const struct ap_config *c, uint8_t type, const uint8_t to[6])
{
	uint8_t h[24] = { type };

	memcpy(h + 4, to, 6);
	memcpy(h + 10, c->mac, 6);
	memcpy(h + 16, c->mac, 6);
	ap_put(o, h, sizeof(h));                /* (the sequence number is the sender's) */
}

static uint16_t
ap_capability(const struct ap_config *c)
{
	return (uint16_t)(0x0001 | (c->rsn ? 0x0010 : 0) | (c->mhz < 4000 ? 0x0420 : 0));
}

static void
ap_put_rates(struct ap_out *o, const struct ap_config *c, bool extended)
{
	static const uint8_t g[] = { 1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 };
	static const uint8_t a[] = { 1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };
	static const uint8_t more[] = { 50, 4, 0x30, 0x48, 0x60, 0x6c };

	if (!extended) {
		ap_put(o, c->mhz < 4000 ? g : a, sizeof(g));
	} else if (c->mhz < 4000) {
		ap_put(o, more, sizeof(more));
	}
}

static void
ap_put_ht_caps(struct ap_out *o)
{
	uint8_t ht[28] = { 45, 26, AP_HT_CAPS & 0xff, AP_HT_CAPS >> 8, 0x1b, 0xff };    /* 64 KB A-MPDUs, 8 us apart; MCS 0 to 7 */

	ap_put(o, ht, sizeof(ht));
}

static void
ap_put_ht_operation(struct ap_out *o, const struct ap_config *c)
{
	uint8_t op[24] = { 61, 22, c->channel };

	ap_put(o, op, sizeof(op));
}

static void
ap_put_wmm(struct ap_out *o)
{
	static const uint8_t wmm[] = {
		221, 24, 0x00, 0x50, 0xf2, 2, 1, 1, 0x80, 0x00,
		0x03, 0xa4, 0x00, 0x00, 0x27, 0xa4, 0x00, 0x00, 0x42, 0x43, 0x5e, 0x00, 0x62, 0x32, 0x2f, 0x00
	};

	ap_put(o, wmm, sizeof(wmm));
}

/* A beacon or a probe response; `tim`: where the beacon's traffic map is, which the firmware fills. 0: it does not fit. */
static uint32_t
ap_beacon(const struct ap_config *c, uint8_t *frame, size_t size, bool beacon, const uint8_t to[6], uint32_t *tim)
{
	struct ap_out o = { frame, frame + size, false };
	const uint16_t cap = ap_capability(c);
	uint8_t fixed[12] = { 0 }, ssid[2] = { 0, beacon && c->hidden ? 0 : c->ssid_len };

	ap_put_header(&o, c, beacon ? AP_FC_BEACON : AP_FC_PROBE_RESP, to);
	fixed[8] = 100;                         /* the interval, in 1024 us */
	fixed[10] = (uint8_t)cap;
	fixed[11] = (uint8_t)(cap >> 8);
	ap_put(&o, fixed, sizeof(fixed));
	ap_put(&o, ssid, sizeof(ssid));
	ap_put(&o, c->ssid, ssid[1]);
	ap_put_rates(&o, c, false);
	{
		uint8_t ds[3] = { 3, 1, c->channel };

		ap_put(&o, ds, sizeof(ds));
	}
	if (beacon) {
		static const uint8_t map[6] = { 5, 4, 0, 1, 0, 0 };

		if (tim != NULL) {
			*tim = (uint32_t)(o.at - frame);
		}
		ap_put(&o, map, sizeof(map));
	}
	if (c->mhz < 4000) {
		static const uint8_t erp[3] = { 42, 1, 0 };

		ap_put(&o, erp, sizeof(erp));
	}
	ap_put_ht_caps(&o);
	if (c->rsn) {
		static const uint8_t rsn[22] = {        /* WPA2: AES both ways, a passphrase */
			48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0x0c, 0x00
		};

		ap_put(&o, rsn, sizeof(rsn));
	}
	ap_put_rates(&o, c, true);
	ap_put_ht_operation(&o, c);
	ap_put_wmm(&o);
	for (size_t at = 0; at + 2 <= c->extra_len && at + 2 + c->extra[at + 1] <= c->extra_len; at += 2u + c->extra[at + 1]) {
		const uint8_t id = c->extra[at];
		const size_t n = 2u + c->extra[at + 1];

		/* (not a second name, traffic map or RSN; and what does not fit is left out, whole) */
		if (id != 0 && id != 5 && id != 48 && (size_t)(o.end - o.at) >= n) {
			ap_put(&o, c->extra + at, n);
		}
	}
	return o.full ? 0 : (uint32_t)(o.at - frame);
}

/* Whether a probe request is for us: our name, or any network (unless ours is hidden). */
static bool
ap_probe_is_ours(const struct ap_config *c, const uint8_t *frame, size_t len)
{
	const uint8_t *ssid = len > 24 ? ap_find_ie(frame + 24, len - 24, 0) : NULL;

	if (ssid == NULL || ssid[1] == 0) {
		return !c->hidden;
	}
	return ssid[1] == c->ssid_len && memcmp(ssid + 2, c->ssid, c->ssid_len) == 0;
}

/* An association or reassociation request for our name. The rates only those the radio has: the firmware stops at others. */
static bool
ap_read_request(const struct ap_config *c, const uint8_t *frame, size_t len, struct ap_client *out)
{
	const bool again = len >= 1 && frame[0] == AP_FC_REASSOC_REQ;
	const size_t head = again ? 34 : 28;
	const uint8_t *ies = frame + head, *e;
	static const uint8_t ids[2] = { 1, 50 };
	size_t n;

	if (len < head) {
		return false;
	}
	n = len - head;
	if ((e = ap_find_ie(ies, n, 0)) == NULL || e[1] != c->ssid_len || memcmp(e + 2, c->ssid, c->ssid_len) != 0) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	memcpy(out->mac, frame + 10, 6);
	out->reassoc = again;
	out->wmm = ap_wants_wmm(ies, n);
	if ((e = ap_find_ie(ies, n, 45)) != NULL && e[1] >= 26) {
		out->ht = true;
		out->ht_caps = (uint16_t)(e[2] | e[3] << 8);
		out->ht_ampdu = e[4];
		out->ht_mcs = e[5];
	}
	for (unsigned k = 0; k < 2; k++) {
		if ((e = ap_find_ie(ies, n, ids[k])) == NULL) {
			continue;
		}
		for (unsigned i = 0; i < e[1] && out->nrates < sizeof(out->rates); i++) {
			const uint8_t r = e[2 + i] & 0x7f;
			const bool cck = r == 2 || r == 4 || r == 11 || r == 22;

			if ((cck && c->mhz < 4000) || r == 12 || r == 18 || r == 24 || r == 36 || r == 48 || r == 72 || r == 96 || r == 108) {
				out->rates[out->nrates++] = r;
			}
		}
	}
	if (out->nrates == 0) {
		return false;                   /* nothing it and we both speak */
	}
	/* what hostapd asks for later: the RSN element, and RSNX */
	for (unsigned k = 0; k < 2; k++) {
		if ((e = ap_find_ie(ies, n, k == 0 ? 48 : 244)) != NULL && out->ie_len + 2u + e[1] <= sizeof(out->ie)) {
			memcpy(out->ie + out->ie_len, e, 2u + e[1]);
			out->ie_len = (uint16_t)(out->ie_len + 2u + e[1]);
		}
	}
	return true;
}

static uint32_t
ap_assoc_response(const struct ap_config *c, uint8_t *frame, size_t size, const struct ap_client *to, uint16_t aid, uint16_t status)
{
	struct ap_out o = { frame, frame + size, false };
	const uint16_t cap = ap_capability(c), id = (uint16_t)(0xc000 | aid);
	const uint8_t fixed[6] = { (uint8_t)cap, (uint8_t)(cap >> 8), (uint8_t)status, (uint8_t)(status >> 8), (uint8_t)id, (uint8_t)(id >> 8) };

	ap_put_header(&o, c, to->reassoc ? AP_FC_REASSOC_RESP : AP_FC_ASSOC_RESP, to->mac);
	ap_put(&o, fixed, sizeof(fixed));
	ap_put_rates(&o, c, false);
	ap_put_rates(&o, c, true);
	if (to->ht) {
		ap_put_ht_caps(&o);
		ap_put_ht_operation(&o, c);
	}
	if (to->wmm) {
		ap_put_wmm(&o);
	}
	return o.full ? 0 : (uint32_t)(o.at - frame);
}

/* A client's data frame as Ethernet: to the AP (ToDS), addresses BSSID, sender, destination. 0: not one. */
static size_t
ap_to_ethernet(const uint8_t *f, size_t len, const uint8_t bssid[6], uint8_t *eth, size_t size)
{
	static const uint8_t snap[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };

	if (len < 32 || (f[0] & 0x0c) != 0x08 || (f[1] & 3) != 1 || memcmp(f + 4, bssid, 6) != 0 || (f[10] & 1) != 0 ||
	    memcmp(f + 24, snap, 6) != 0 || len - 32 + 14 > size) {
		return 0;
	}
	memcpy(eth, f + 16, 6);
	memcpy(eth + 6, f + 10, 6);
	memcpy(eth + 12, f + 30, 2);
	memcpy(eth + 14, f + 32, len - 32);
	return len - 32 + 14;
}
#endif
