/*
 * HakiOS: the SIM as the modem describes it, and its activation. Read from the UIM card status CommCenter itself asks for
 * and is told of (Get Card Status 0x2f, Card Status Change 0x32): nothing is polled. With a USIM ready in logical slot 1
 * that no primary GW session has (application index 0xffff), the modem registers with no subscription: the bridge then
 * sends Change Provisioning Session (0x38: primary GW, activate, slot 1, the USIM's AID), as Android's qcril does, but
 * only when neither the modem nor CommCenter did within CBU_WAIT_MS. Never holds or prints an ICCID, IMSI or the AID.
 * Layout and remedy as in hakios-thyme (hakios.uim_status.h, hakios.thyme_pcie2.c; MIT, the HakiOS authors).
 */
#ifndef COACHZ_BB_UIM_H
#define COACHZ_BB_UIM_H

#include "coachz_bb_data.h"

#define CBU_CARD_STATUS 0x10u           /* the TLV, in the answer and in the indication */
#define CBU_PROVISION 0x0038u
#define CBU_NONE 0xffffu
#define CBU_SLOTS 4u
#define CBU_WAIT_MS 15000u
#define CBU_TRIES 3u
#define CBU_READY 7u                    /* application state */

struct cbu_slot { uint8_t card, error, apps, type, state, pin1; };   /* the first USIM/SIM: type 1 SIM, 2 USIM, 0 none */
struct cbu_card {
    uint16_t primary, secondary;        /* GW sessions: slot << 8 | application, 0xffff none */
    uint8_t slots;
    struct cbu_slot slot[CBU_SLOTS];
    uint8_t aid_len, aid[32];           /* slot 1's ready USIM/SIM */
};
struct cbu {
    struct cbu_card card;
    uint32_t since, tries;              /* since: ready without a session (0: not so) */
    uint8_t known;
};

/* 1 and *c: the whole TLV was understood */
static inline int cbu_parse(struct cbu_card *c, const uint8_t *v, uint32_t n)
{
    *c = (struct cbu_card){ 0 };
    if (n < 9u) return 0;
    c->primary = (uint16_t)cbd_rd16(v);
    c->secondary = (uint16_t)cbd_rd16(v + 4);
    c->slots = v[8];
    if (c->slots > CBU_SLOTS) return 0;
    uint32_t at = 9;
    for (uint32_t s = 0; s < c->slots; s++) {
        if (n - at < 6u) return 0;
        struct cbu_slot *o = &c->slot[s];
        o->card = v[at]; o->error = v[at + 4]; o->apps = v[at + 5];
        at += 6u;
        for (uint32_t a = 0; a < o->apps; a++) {
            /* type, state, personalization (state, feature, retries, unblock), AID length, AID, UPIN, PIN1 x3, PIN2 x3 */
            if (n - at < 7u || n - at - 7u < (uint32_t)v[at + 6] + 7u) return 0;
            const uint32_t type = v[at], state = v[at + 1], len = v[at + 6];
            if ((type == 1u || type == 2u) && !o->type) {
                o->type = (uint8_t)type; o->state = (uint8_t)state; o->pin1 = v[at + 7u + len + 1u];
                if (s == 0 && o->card == 1u && state == CBU_READY && len && len <= sizeof c->aid) {
                    c->aid_len = (uint8_t)len;
                    for (uint32_t i = 0; i < len; i++) c->aid[i] = v[at + 7u + i];
                }
            }
            at += 7u + len + 7u;
        }
    }
    return 1;
}

static inline int cbu_same(const struct cbu_card *a, const struct cbu_card *b)
{
    if (a->primary != b->primary || a->secondary != b->secondary || a->slots != b->slots) return 0;
    for (uint32_t i = 0; i < CBU_SLOTS; i++)
        if (a->slot[i].card != b->slot[i].card || a->slot[i].error != b->slot[i].error || a->slot[i].apps != b->slot[i].apps ||
            a->slot[i].type != b->slot[i].type || a->slot[i].state != b->slot[i].state || a->slot[i].pin1 != b->slot[i].pin1) return 0;
    return 1;
}

/* A UIM message from the modem for CommCenter: 1 when it says something new of the card. */
static inline int cbu_note(struct cbu *u, const uint8_t *sdu, uint32_t n, uint32_t now)
{
    if (!cbd_sdu_ok(sdu, n)) return 0;
    const uint32_t message = cbd_rd16(sdu + 3);
    if (!((sdu[0] == 2u && message == 0x2fu && !cbd_error(sdu, n)) || (sdu[0] == 4u && message == 0x32u))) return 0;
    uint32_t len = 0;
    const uint8_t *v = cbd_find(sdu, n, CBU_CARD_STATUS, &len);
    struct cbu_card c;
    if (!v || !cbu_parse(&c, v, len)) return 0;
    const int news = !u->known || !cbu_same(&u->card, &c);
    if (c.primary != CBU_NONE || !c.aid_len) u->since = 0;
    else if (!u->since) u->since = now ? now : 1u;
    if (!c.slots || c.slot[0].card != 1u) u->tries = 0;      /* the card went: the next one starts anew */
    u->card = c;
    u->known = 1;
    return news;
}

/* The activation, when it is due: its length in `sdu`, or 0. */
static inline uint32_t cbu_provision(struct cbu *u, uint32_t now, uint32_t txn, uint8_t *sdu, uint32_t room)
{
    const uint32_t tlvs = 5u + 5u + u->card.aid_len;
    if (!u->since || now - u->since < CBU_WAIT_MS || u->tries >= CBU_TRIES || room < 7u + tlvs) return 0;
    u->tries++;
    u->since = now ? now : 1u;
    uint8_t v[2 + sizeof u->card.aid];
    v[0] = 0; v[1] = 1;                                     /* primary GW, activate */
    uint32_t w = cbd_tlv(sdu + 7, room - 7u, 0x01, v, 2);
    v[0] = 1; v[1] = u->card.aid_len;                       /* logical slot 1, the application */
    for (uint32_t i = 0; i < u->card.aid_len; i++) v[2 + i] = u->card.aid[i];
    w += cbd_tlv(sdu + 7 + w, room - 7u - w, 0x10, v, 2u + u->card.aid_len);
    return cbd_request(sdu, txn, CBU_PROVISION, w);
}

#endif /* COACHZ_BB_UIM_H */
