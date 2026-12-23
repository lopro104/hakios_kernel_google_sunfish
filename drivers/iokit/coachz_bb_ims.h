/* SPDX-License-Identifier: APSL-2.0 */
/*
 * Calls over 4G (VoLTE): the modem registers with the network's IMS and carries the calls itself, but it asks the phone's
 * side for the data connection they go over, with QMI service 0x302 ("IMS DCM"; on this phone's Android imsdatadaemon
 * serves it, and ims_rtp_daemon service 0x28). This file answers them. Portable and host-tested; no kernel code.
 *
 * The sequence and what it needs were found by melvincarroz (ios-hyper, drivers/board/mpss.c, "IMS (VoLTE)", APSL-2.0, a
 * Snapdragon 8 Elite Gen 5 whose calls work) and in the captures of the Mi 10S port (thyme, docs/cellular.md, "The IMSDCM
 * exchange"); this is written after them:
 *   modem  REQ 0x20 {01: APN's length, APN, words; 10: sequence; 12: instance}
 *   phone  RSP 0x20 {02: ok, 10: handle, 11: the sequence, 12: the instance}; then the connection, by a WDS client of the
 *          phone's: Bind Mux Data Port 0xa2, Bind Subscription 0xaf, Set IP Family 0x4d, the profile that names the APN
 *          (0x2b), Start 0x20, Get Current Settings 0x2d; its address claimed on the link (below); then
 *   phone  IND 0x20 {02: ok, 01: handle, 10: sequence, 11: family word (1: IPv6), length, the address as text, 12: instance}
 *   modem  REQ 0x21: it lets the connection go; RSP {02, 10: 0xfa, 11: instance}, IND 0x20 with error 13 and no address.
 * The address told is not the connection's own but one of the phone's side in the same /64, and the modem takes it only once
 * it was used on the link: neighbour solicitations for it and a router solicitation, as Android's kernel sends by itself.
 * IPv4, when the network refuses IPv6, needs none of that.
 *
 * The IMS service (settings, 0x12) is told that calls are wanted, as Android does at each start; IMSA (0x21) is asked whether
 * the modem is registered. The number and SIP addresses in IMSA's messages are not read.
 */
#ifndef COACHZ_BB_IMS_H
#define COACHZ_BB_IMS_H

#include "coachz_bb_data.h"

#define CBI_SVC_DCM 0x302u
#define CBI_SVC_RTP 0x28u
#define CBI_SVC_IMSS 0x12u
#define CBI_SVC_IMSA 0x21u
#define CBI_PORT_DCM 0x4010u          /* local QRTR ports (coachz_bb_qmux.h's start at 0x4100) */
#define CBI_PORT_RTP 0x4011u
#define CBI_MUX 5u                    /* 1 to 4 are pdp_ip0 to pdp_ip3 */
#define CBI_HANDLE 0x15u
#define CBI_PROFILES 16u
#define CBI_TLVS 96u
#define CBI_QUEUE 24u
#define CBI_PACKET 72u
#define CBI_CLAIM_MS 300u
#define CBI_ANSWER_MS 60000u          /* a start can take a while; without an answer the connection is given up */
#define CBI_RETRY_MS 30000u
#define CBI_TRIES 5u

#define CBI_WDS_PROFILE 0x2bu
#define CBI_WDS_SUBSCRIPTION 0xafu
#define CBI_WDS_START 0x20u
#define CBI_WDS_STOP 0x21u
#define CBI_WDS_STATUS 0x22u
#define CBI_WDS_SETTINGS 0x2du
#define CBI_WDS_FAMILY 0x4du

enum cbi_state { CBI_IDLE, CBI_BIND, CBI_SUBSCRIPTION, CBI_FAMILY, CBI_PROFILE, CBI_START, CBI_SETTINGS, CBI_CLAIM, CBI_TELL, CBI_UP };

struct cbi_msg {
    uint32_t service;                 /* DCM, RTP: from our own port to node and port; else to the modem's service */
    uint32_t node, port, n;
    uint8_t sdu[7u + CBI_TLVS];
};
struct cbi {
    enum cbi_state state;
    uint8_t wanted, known, ipv4, profile, scan, tries, asked_imsa, asked_imss, apn_len;
    uint8_t registered;               /* IMSA: 0 no, 1 registering, 2 yes, 3 limited; 0xff not told */
    uint8_t voice, sms;               /* IMSA's services: 0 no, 1 limited, 2 yes; 0xff not told */
    uint16_t txn, wds_txn, stale_txn, reg_error, start_error, end_reason, set_error;   /* set_error: of the settings; 0xffff not answered */
    uint32_t node, port, sequence, instance, handle, since, asks, ups, refused, lost, ind_txn;
    char apn[64];
    uint8_t address[16], local[16];
    struct cbi_msg q[CBI_QUEUE];
    uint32_t head, count;
    uint8_t packet[4][CBI_PACKET];
    uint8_t packets, sent;            /* bits: which of packet[] waits; how many ever went */
};

static inline void cbi_copy(uint8_t *to, const uint8_t *from, uint32_t n) { while (n--) *to++ = *from++; }
static inline int cbi_same(const uint8_t *a, const uint8_t *b, uint32_t n) { while (n--) if (*a++ != *b++) return 0; return 1; }

static inline void cbi_init(struct cbi *c)
{
    uint8_t *p = (uint8_t *)c;
    for (uint32_t i = 0; i < sizeof *c; i++) p[i] = 0;
    c->registered = c->voice = c->sms = 0xff;
    c->set_error = 0xffff;
}

/* ------------------------------------------------------------------ messages */
static inline void cbi_put(struct cbi *c, uint32_t service, uint32_t flags, uint32_t txn, uint32_t message, const uint8_t *tlvs, uint32_t len)
{
    if (c->count == CBI_QUEUE || len > CBI_TLVS) { c->lost++; return; }
    struct cbi_msg *m = &c->q[(c->head + c->count++) % CBI_QUEUE];
    m->service = service;
    m->node = c->node;
    m->port = c->port;
    m->n = cbd_request(m->sdu, txn, message, len);
    m->sdu[0] = (uint8_t)flags;
    if (len) cbi_copy(m->sdu + 7, tlvs, len);
}
static inline int cbi_next(struct cbi *c, struct cbi_msg *out)
{
    if (!c->count) return 0;
    *out = c->q[c->head];
    c->head = (c->head + 1u) % CBI_QUEUE;
    c->count--;
    return 1;
}
static inline void cbi_ask(struct cbi *c, uint32_t service, uint32_t message, const uint8_t *tlvs, uint32_t len)
{
    if (++c->txn == 0) c->txn = 1;
    if (service == CBD_SVC_WDS) c->wds_txn = c->txn;
    cbi_put(c, service, 0u, c->txn, message, tlvs, len);
}
static inline uint32_t cbi_byte(uint8_t *t, uint32_t at, uint32_t type, uint32_t v)
{
    const uint8_t b = (uint8_t)v;
    return at + cbd_tlv(t + at, CBI_TLVS - at, type, &b, 1);
}
static inline uint32_t cbi_word(uint8_t *t, uint32_t at, uint32_t type, uint32_t v) { return at + cbd_tlv_u32(t + at, CBI_TLVS - at, type, v); }
/* the word of a TLV; `none` when it is not there */
static inline uint32_t cbi_read(const uint8_t *sdu, uint32_t n, uint32_t type, uint32_t none)
{
    uint32_t len = 0;
    const uint8_t *v = cbd_find(sdu, n, type, &len);
    if (!v || !len) return none;
    return len >= 4u ? cbd_rd32(v) : len >= 2u ? cbd_rd16(v) : v[0];
}

/* ------------------------------------------------------------------ the connection */
static inline uint32_t cbi_text6(char *out, const uint8_t *a)
{
    uint32_t n = 0;
    for (uint32_t g = 0; g < 8u; g++) {
        const uint32_t v = (uint32_t)a[2 * g] << 8 | a[2 * g + 1];
        int on = 0;
        if (g) out[n++] = ':';
        for (int s = 12; s >= 0; s -= 4) {
            const uint32_t d = v >> s & 15u;
            if (d || on || !s) { out[n++] = "0123456789abcdef"[d]; on = 1; }
        }
    }
    return n;
}
static inline uint32_t cbi_text4(char *out, const uint8_t *a)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < 4u; i++) {
        if (i) out[n++] = '.';
        if (a[i] >= 100u) out[n++] = (char)('0' + a[i] / 100u);
        if (a[i] >= 10u) out[n++] = (char)('0' + a[i] / 10u % 10u);
        out[n++] = (char)('0' + a[i] % 10u);
    }
    return n;
}
/* up: the address; else it is gone (error 13, as imsdatadaemon says it) */
static inline void cbi_indicate(struct cbi *c, int up)
{
    uint8_t t[CBI_TLVS], v[5 + 40] = { 0 };
    uint8_t result[4] = { 0, 0, (uint8_t)(up ? 0 : 13), 0 };
    uint32_t at = 0;
    if (!c->known) return;
    at += cbd_tlv(t + at, CBI_TLVS - at, 0x02, result, 4);
    at = cbi_byte(t, at, 0x01, CBI_HANDLE);
    at = cbi_word(t, at, 0x10, c->sequence);
    if (up) {
        const uint32_t n = c->ipv4 ? cbi_text4((char *)v + 5, c->address) : cbi_text6((char *)v + 5, c->address);
        v[0] = c->ipv4 ? 0 : 1;
        v[4] = (uint8_t)n;
        at += cbd_tlv(t + at, CBI_TLVS - at, 0x11, v, 5u + n);
    }
    at = cbi_word(t, at, 0x12, c->instance);
    cbi_put(c, CBI_SVC_DCM, 4u, ++c->ind_txn & 0xffffu, 0x20, t, at);
}
static inline void cbi_ask_registration(struct cbi *c)
{
    cbi_ask(c, CBI_SVC_IMSA, 0x20, 0, 0);
    cbi_ask(c, CBI_SVC_IMSA, 0x21, 0, 0);
}
static inline void cbi_enter(struct cbi *c, enum cbi_state state, uint32_t now) { c->state = state; c->since = now; }

static inline void cbi_stop(struct cbi *c, uint32_t now)
{
    if (c->handle) {
        uint8_t t[8];
        cbi_ask(c, CBD_SVC_WDS, CBI_WDS_STOP, t, cbd_tlv_u32(t, sizeof t, 0x01, c->handle));
    } else if (c->state == CBI_START) {
        c->stale_txn = c->wds_txn;    /* its answer comes later, with a handle nobody wants */
    }
    c->handle = 0;
    c->packets = 0;
    cbi_enter(c, CBI_IDLE, now);
}
static inline void cbi_start(struct cbi *c, uint32_t now)
{
    uint8_t t[24];
    const uint8_t mux = CBI_MUX;
    uint32_t at = cbd_tlv_endpoint(t, sizeof t, 0x10);
    at += cbd_tlv(t + at, sizeof t - at, 0x11, &mux, 1);
    c->tries++;
    cbi_ask(c, CBD_SVC_WDS, CBD_WDS_BIND_MUX_DATA_PORT, t, at);
    cbi_enter(c, CBI_BIND, now);
}
static inline void cbi_family(struct cbi *c, uint32_t now)
{
    uint8_t t[8];
    cbi_ask(c, CBD_SVC_WDS, CBI_WDS_FAMILY, t, cbi_byte(t, 0, 0x01, c->ipv4 ? 4 : 6));
    cbi_enter(c, CBI_FAMILY, now);
}
static inline void cbi_profile(struct cbi *c, uint32_t index, uint32_t now)
{
    uint8_t t[8];
    const uint8_t which[2] = { 0, (uint8_t)index };          /* 3GPP, its number */
    c->scan = (uint8_t)index;
    cbi_ask(c, CBD_SVC_WDS, CBI_WDS_PROFILE, t, cbd_tlv(t, sizeof t, 0x01, which, 2));
    cbi_enter(c, CBI_PROFILE, now);
}
static inline void cbi_connect(struct cbi *c, uint32_t now)
{
    uint8_t t[CBI_TLVS];
    uint32_t at = cbi_byte(t, 0, 0x19, c->ipv4 ? 4 : 6);
    if (c->profile) at = cbi_byte(t, at, 0x31, c->profile);
    else at += cbd_tlv(t + at, CBI_TLVS - at, 0x14, (const uint8_t *)c->apn, c->apn_len);
    at = cbi_byte(t, at, 0x35, 1);                           /* started for a program, not by the modem */
    cbi_ask(c, CBD_SVC_WDS, CBI_WDS_START, t, at);
    cbi_enter(c, CBI_START, now);
}

/* the internet checksum of an ICMPv6 message with its pseudo header */
static inline uint32_t cbi_checksum(const uint8_t *ip, uint32_t icmp_len)
{
    uint32_t sum = icmp_len + 58u;
    for (uint32_t i = 8; i < 40u + icmp_len; i += 2) sum += (uint32_t)ip[i] << 8 | (i + 1u < 40u + icmp_len ? ip[i + 1] : 0u);
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return ~sum & 0xffffu;
}
/* which: its place in packet[]; src NULL: the unspecified address */
static inline void cbi_icmp(struct cbi *c, uint32_t which, const uint8_t *src, const uint8_t *dst, const uint8_t *icmp, uint32_t n)
{
    uint8_t *p = c->packet[which];
    for (uint32_t i = 0; i < CBI_PACKET; i++) p[i] = 0;
    p[0] = 0x60; p[5] = (uint8_t)n; p[6] = 58; p[7] = 255;
    if (src) cbi_copy(p + 8, src, 16);
    cbi_copy(p + 24, dst, 16);
    cbi_copy(p + 40, icmp, n);
    const uint32_t sum = cbi_checksum(p, n);
    p[42] = (uint8_t)(sum >> 8);
    p[43] = (uint8_t)sum;
    c->packets |= (uint8_t)(1u << which);
}
static inline void cbi_solicit(struct cbi *c, uint32_t which, const uint8_t *target)
{
    uint8_t icmp[24] = { 135 }, group[16] = { 0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0xff, target[13], target[14], target[15] };
    cbi_copy(icmp + 8, target, 16);
    cbi_icmp(c, which, 0, group, icmp, sizeof icmp);
}
static inline void cbi_claim(struct cbi *c)
{
    static const uint8_t routers[16] = { 0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2 };
    static const uint8_t rs[8] = { 133 };
    for (uint32_t i = 0; i < 16u; i++) c->local[i] = i >= 8u ? c->address[i] : 0;
    c->local[0] = 0xfe;
    c->local[1] = 0x80;
    cbi_solicit(c, 0, c->local);
    cbi_icmp(c, 1, c->local, routers, rs, sizeof rs);
    cbi_solicit(c, 2, c->address);
}
/* A packet for the connection's link, or 0; the caller says whether it went with cbi_packet_sent. */
static inline const uint8_t *cbi_packet_next(const struct cbi *c, uint32_t *which, uint32_t *n)
{
    for (uint32_t i = 0; i < 4u; i++)
        if (c->packets & 1u << i) { *which = i; *n = 40u + c->packet[i][5]; return c->packet[i]; }
    return 0;
}
static inline void cbi_packet_sent(struct cbi *c, uint32_t which) { c->packets &= (uint8_t)~(1u << which); c->sent++; }
/* A packet from the modem on the connection's link: a neighbour solicitation for our address is answered. */
static inline void cbi_packet(struct cbi *c, const uint8_t *ip, uint32_t n)
{
    static const uint8_t none[16] = { 0 }, all[16] = { 0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
    if (c->ipv4 || c->state < CBI_CLAIM || n < 64u || ip[0] >> 4 != 6u || ip[6] != 58u || ip[7] != 255u || ip[40] != 135u) return;
    if (!cbi_same(ip + 48, c->address, 16) && !cbi_same(ip + 48, c->local, 16)) return;
    const int dad = cbi_same(ip + 8, none, 16);
    uint8_t target[16], to[16], icmp[24] = { 136, 0, 0, 0, (uint8_t)(dad ? 0x20 : 0x60) };
    cbi_copy(target, ip + 48, 16);
    cbi_copy(to, dad ? all : ip + 8, 16);
    cbi_copy(icmp + 8, target, 16);
    cbi_icmp(c, 3, target, to, icmp, sizeof icmp);
}

/* ------------------------------------------------------------------ what the modem says */
static inline void cbi_refuse(struct cbi *c, uint32_t error, uint32_t now)
{
    c->refused++;
    c->start_error = (uint16_t)error;
    if (!c->ipv4 && c->state == CBI_START) { c->ipv4 = 1; cbi_family(c, now); return; }   /* the network may have IPv4 only */
    c->ipv4 = 0;
    cbi_stop(c, now);
    cbi_indicate(c, 0);
}
static inline void cbi_wds(struct cbi *c, const uint8_t *sdu, uint32_t n, uint32_t now)
{
    const uint32_t message = cbd_rd16(sdu + 3);
    uint32_t len = 0;
    if (sdu[0] == 4u) {
        const uint8_t *v = cbd_find(sdu, n, 0x01, &len);
        if (message == CBI_WDS_STATUS && c->handle && v && len && v[0] == 1u) {   /* the network or the modem ended it */
            c->end_reason = (uint16_t)cbi_read(sdu, n, 0x10, 0);
            c->handle = 0;
            c->tries = 0;
            cbi_stop(c, now);
            cbi_indicate(c, 0);
        }
        return;
    }
    if (sdu[0] != 2u) return;
    const uint32_t error = cbd_error(sdu, n);
    if (message == CBI_WDS_START && c->stale_txn && cbd_rd16(sdu + 1) == c->stale_txn) {
        c->stale_txn = 0;
        if (!error && (c->handle = cbi_read(sdu, n, 0x01, 0)) != 0) {
            uint8_t t[8];
            const uint16_t mine = c->wds_txn;                /* (what a newer start waits for stays) */
            cbi_ask(c, CBD_SVC_WDS, CBI_WDS_STOP, t, cbd_tlv_u32(t, sizeof t, 0x01, c->handle));
            c->wds_txn = mine;
            c->handle = 0;
        }
        return;
    }
    if (cbd_rd16(sdu + 1) != c->wds_txn) return;
    switch (c->state) {
    case CBI_BIND:
        if (error) { cbi_refuse(c, error, now); return; }
        {
            uint8_t t[8];
            cbi_ask(c, CBD_SVC_WDS, CBI_WDS_SUBSCRIPTION, t, cbd_tlv_u32(t, sizeof t, 0x01, 1));
            cbi_enter(c, CBI_SUBSCRIPTION, now);
        }
        return;
    case CBI_SUBSCRIPTION:                                   /* (a modem for one SIM may not know it) */
        cbi_family(c, now);
        return;
    case CBI_FAMILY:
        if (c->profile) cbi_connect(c, now);
        else cbi_profile(c, 1, now);
        return;
    case CBI_PROFILE: {
        const uint8_t *v = error ? 0 : cbd_find(sdu, n, 0x14, &len);
        uint32_t i = 0;
        while (v && i < len && i < c->apn_len && (v[i] | 0x20) == ((uint8_t)c->apn[i] | 0x20)) i++;
        if (v && len == c->apn_len && i == len) { c->profile = c->scan; cbi_connect(c, now); }
        else if (c->scan < CBI_PROFILES) cbi_profile(c, c->scan + 1u, now);
        else cbi_connect(c, now);                            /* no profile names it: by its name */
        return;
    }
    case CBI_START: {
        uint8_t t[8];
        c->handle = error ? 0 : cbi_read(sdu, n, 0x01, 0);
        if (!c->handle) { cbi_refuse(c, error, now); return; }
        cbi_ask(c, CBD_SVC_WDS, CBI_WDS_SETTINGS, t, cbd_tlv_u32(t, sizeof t, 0x10, 0x0140a218u));   /* (imsdaemon's) */
        cbi_enter(c, CBI_SETTINGS, now);
        return;
    }
    case CBI_SETTINGS: {
        const uint8_t *v;
        if (c->ipv4) {
            if (!(v = cbd_find(sdu, n, 0x1e, &len)) || len != 4u) { cbi_refuse(c, error, now); return; }
            for (uint32_t i = 0; i < 4u; i++) c->address[i] = v[3u - i];
            cbi_enter(c, CBI_TELL, now);
            return;
        }
        if ((!(v = cbd_find(sdu, n, 0x26, &len)) || len < 16u) && (!(v = cbd_find(sdu, n, 0x25, &len)) || len < 16u)) {
            cbi_refuse(c, error, now);
            return;
        }
        cbi_copy(c->address, v, 16);
        c->address[8] ^= 2;                                  /* of the phone's side: same /64, an EUI-64 kind of identifier */
        c->address[11] = 0xff;
        c->address[12] = 0xfe;
        cbi_claim(c);
        cbi_enter(c, CBI_CLAIM, now);
        return;
    }
    default:
        return;
    }
}
static inline void cbi_dcm(struct cbi *c, uint32_t node, uint32_t port, const uint8_t *sdu, uint32_t n, uint32_t now)
{
    const uint32_t txn = cbd_rd16(sdu + 1), message = cbd_rd16(sdu + 3);
    const uint8_t ok[4] = { 0 };
    uint8_t t[CBI_TLVS];
    uint32_t len = 0, at = cbd_tlv(t, sizeof t, 0x02, ok, 4);
    if (sdu[0] != 0) return;
    if (message == 0x20u || message == 0x21u || !c->known) { c->node = node; c->port = port; c->known = 1; }
    if (message == 0x20u) {
        const uint8_t *v = cbd_find(sdu, n, 0x01, &len);
        if (v && len && v[0] && v[0] < sizeof c->apn && 1u + v[0] <= len) {
            if (c->apn_len != v[0] || !cbi_same((const uint8_t *)c->apn, v + 1, v[0])) c->profile = 0;
            cbi_copy((uint8_t *)c->apn, v + 1, v[0]);
            c->apn_len = v[0];
        }
        c->asks++;
        c->sequence = cbi_read(sdu, n, 0x10, 0);
        c->instance = cbi_read(sdu, n, 0x12, 1);
        at = cbi_byte(t, at, 0x10, CBI_HANDLE);
        at = cbi_word(t, at, 0x11, c->sequence);
        at = cbi_word(t, at, 0x12, c->instance);
        cbi_put(c, CBI_SVC_DCM, 2u, txn, message, t, at);
        c->wanted = 1;
        c->tries = 0;
        if (c->state == CBI_UP) cbi_indicate(c, 1);
    } else if (message == 0x21u) {
        c->instance = cbi_read(sdu, n, 0x10, c->instance);
        at = cbi_byte(t, at, 0x10, 0xfa);
        at = cbi_word(t, at, 0x11, c->instance);
        cbi_put(c, CBI_SVC_DCM, 2u, txn, message, t, at);
        c->wanted = 0;
        cbi_stop(c, now);
        cbi_indicate(c, 0);
    } else {
        const uint32_t was_node = c->node, was_port = c->port;
        c->node = node; c->port = port;
        cbi_put(c, CBI_SVC_DCM, 2u, txn, message, t, at);
        c->node = was_node; c->port = was_port;
    }
}
static inline void cbi_rtp(struct cbi *c, uint32_t node, uint32_t port, const uint8_t *sdu, uint32_t n)
{
    const uint32_t txn = cbd_rd16(sdu + 1), message = cbd_rd16(sdu + 3), was_node = c->node, was_port = c->port;
    const uint8_t ok[4] = { 0 };
    uint8_t t[CBI_TLVS];
    uint32_t len = 0;
    if (sdu[0] != 0) return;
    c->node = node; c->port = port;
    cbi_put(c, CBI_SVC_RTP, 2u, txn, message, t, cbd_tlv(t, sizeof t, 0x02, ok, 4));
    const uint8_t *v = cbd_find(sdu, n, 0x01, &len);
    if (message == 0x20u && v && len == 4u) {
        uint32_t at = cbi_word(t, 0, 0x01, 0);
        at = cbi_byte(t, at, 0x10, 0);
        at = cbi_word(t, at, 0x11, cbd_rd32(v));
        cbi_put(c, CBI_SVC_RTP, 4u, 1, 0x20, t, at);
    }
    c->node = was_node; c->port = was_port;
}
static inline void cbi_imsa(struct cbi *c, const uint8_t *sdu, uint32_t n)
{
    const uint32_t message = cbd_rd16(sdu + 3);
    if (sdu[0] == 2u && cbd_error(sdu, n)) return;
    if (sdu[0] == 2u && message == 0x20u) {
        c->registered = (uint8_t)cbi_read(sdu, n, 0x12, c->registered);
        c->reg_error = (uint16_t)cbi_read(sdu, n, 0x11, 0);
    } else if (sdu[0] == 4u && message == 0x23u) {
        c->registered = (uint8_t)cbi_read(sdu, n, 0x11, cbi_read(sdu, n, 0x01, 0) ? 2u : 0u);
        c->reg_error = (uint16_t)cbi_read(sdu, n, 0x10, 0);
    } else if ((sdu[0] == 2u && message == 0x21u) || (sdu[0] == 4u && message == 0x24u)) {
        c->sms = (uint8_t)cbi_read(sdu, n, 0x10, c->sms);
        c->voice = (uint8_t)cbi_read(sdu, n, 0x11, c->voice);
    }
}
static inline void cbi_from_modem(struct cbi *c, uint32_t service, uint32_t node, uint32_t port, const uint8_t *sdu, uint32_t n, uint32_t now)
{
    if (!cbd_sdu_ok(sdu, n)) return;
    if (service == CBI_SVC_DCM) cbi_dcm(c, node, port, sdu, n, now);
    else if (service == CBI_SVC_RTP) cbi_rtp(c, node, port, sdu, n);
    else if (service == CBD_SVC_WDS) cbi_wds(c, sdu, n, now);
    else if (service == CBI_SVC_IMSA) cbi_imsa(c, sdu, n);
    else if (service == CBI_SVC_IMSS && sdu[0] == 2u && cbd_rd16(sdu + 3) == 0x8fu) c->set_error = (uint16_t)cbd_error(sdu, n);
}

/* Called often. wds: the data port is set up and the modem's WDS there; imsa, imss: those services are. */
static inline void cbi_step(struct cbi *c, int wds, int imsa, int imss, uint32_t now)
{
    uint8_t t[24];
    uint32_t at;
    if (imss && !c->asked_imss) {
        c->asked_imss = 1;
        cbi_ask(c, CBI_SVC_IMSS, 0x98, t, cbd_tlv_u32(t, sizeof t, 0x01, 0));      /* the first SIM */
        at = cbi_byte(t, 0, 0x10, 1);                        /* calls: yes; video calls: no */
        at = cbi_byte(t, at, 0x11, 0);
        cbi_ask(c, CBI_SVC_IMSS, 0x8f, t, at);
    }
    if (imsa && !c->asked_imsa) {
        c->asked_imsa = 1;
        cbi_ask(c, CBI_SVC_IMSA, 0x33, t, cbd_tlv_u32(t, sizeof t, 0x10, 0));
        at = cbi_byte(t, 0, 0x10, 1);
        at = cbi_byte(t, at, 0x11, 1);
        cbi_ask(c, CBI_SVC_IMSA, 0x22, t, at);
        cbi_ask_registration(c);
    }
    if (c->state == CBI_IDLE) {
        if (c->wanted && wds && c->tries < CBI_TRIES && (!c->tries || now - c->since >= CBI_RETRY_MS)) cbi_start(c, now);
    } else if (c->state == CBI_CLAIM) {
        if (now - c->since >= CBI_CLAIM_MS && (!(c->packets & 7u) || now - c->since >= 10u * CBI_CLAIM_MS)) cbi_enter(c, CBI_TELL, now);
    } else if (c->state == CBI_TELL) {
        c->ups++;
        c->tries = 0;
        cbi_indicate(c, 1);
        cbi_ask_registration(c);
        cbi_enter(c, CBI_UP, now);
    } else if (c->state != CBI_UP && now - c->since >= CBI_ANSWER_MS) {
        cbi_stop(c, now);
        cbi_indicate(c, 0);
    }
}

#endif
