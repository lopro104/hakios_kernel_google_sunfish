/* SPDX-License-Identifier: BSD-2-Clause */
/* drivers/iokit/coachz_bb_voice.h: which calls want sound, and iOS's mute button. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "coachz_bb_qmux.h"
#include "coachz_bb_voice.h"

int main(void)
{
    uint32_t states;
    /* one call of ours, ringing there (state 5, direction 1), then answered (3), then ended (9) */
    uint8_t call[] = { 4, 1, 0, 0x2e, 0, 11, 0, 0x01, 8, 0, 1, 1, 5, 0, 1, 4, 0, 0 };
    assert(cbv_calls(9, call, sizeof call, &states) == 1 && states == 5);
    call[12] = 3;
    assert(cbv_calls(9, call, sizeof call, &states) == 1 && states == 3);
    call[12] = 9;
    assert(cbv_calls(9, call, sizeof call, &states) == 0 && states == 9);
    call[12] = 2; call[14] = 2;                                  /* theirs, ringing here: iOS's own sound */
    assert(cbv_calls(9, call, sizeof call, &states) == 0);

    uint8_t mute[] = { 0, 7, 0, 0x3b, 0, 4, 0, 0x01, 1, 0, 1 };
    assert(cbv_set_mute(0xe1, mute, sizeof mute) == 1);
    mute[10] = 0;
    assert(cbv_set_mute(0xe1, mute, sizeof mute) == 0);
    assert(cbv_set_mute(9, mute, sizeof mute) == -1);            /* another service */
    assert(cbv_set_mute(0xe1, mute, sizeof mute - 1) == -1);     /* cut short */
    mute[3] = 0x33;
    assert(cbv_set_mute(0xe1, mute, sizeof mute) == -1);         /* another message */

    /* two call clients, one per SIM slot: the modem binds the first and refuses the second, as the Pixel 4a's does */
    static struct cbq_bridge b;
    const int one = cbq_client_alloc(&b, 0, 9), two = cbq_client_alloc(&b, 0, 9), nas = cbq_client_alloc(&b, 0, 3);
    const uint32_t p1 = CBQ_PORT_BASE + (uint32_t)one, p2 = CBQ_PORT_BASE + (uint32_t)two;
    uint8_t taken[] = { 2, 1, 0, 0x44, 0, 7, 0, 2, 4, 0, 0, 0, 0, 0 }, refused[] = { 2, 1, 0, 0x44, 0, 7, 0, 2, 4, 0, 1, 0, 0x5e, 0 }, out[64];
    uint8_t all[] = { 2, 9, 1, 0x2f, 0, 18, 0, 2, 4, 0, 0, 0, 0, 0, 0x10, 8, 0, 1, 1, 2, 0, 2, 4, 0, 0 };
    const uint8_t none[] = { 2, 9, 1, 0x2f, 0, 7, 0, 2, 4, 0, 0, 0, 0, 0 };
    assert(cbq_voice_bound(&b, p1, taken, sizeof taken, out, sizeof out) == 0);
    assert(cbq_voice_bound(&b, p2, call, sizeof call, out, sizeof out) == 0);              /* before any answer: as it comes */
    assert(cbq_voice_bound(&b, p2, refused, sizeof refused, out, sizeof out) == 0);        /* iOS is told of the refusal */
    assert(cbq_voice_bound(&b, p1, call, sizeof call, out, sizeof out) == 0);
    assert(cbq_voice_bound(&b, p2, call, sizeof call, out, sizeof out) == CBQ_NOT_ITS_CALL);
    assert(cbq_voice_bound(&b, p1, all, sizeof all, out, sizeof out) == 0);
    assert(cbq_voice_bound(&b, p2, all, sizeof all, out, sizeof out) == sizeof none && !memcmp(out, none, sizeof none));
    assert(cbq_voice_bound(&b, CBQ_PORT_BASE + (uint32_t)nas, call, sizeof call, out, sizeof out) == 0);
    assert(cbq_voice_bound(&b, p2, taken, sizeof taken, out, sizeof out) == 0);            /* bound after all */
    assert(cbq_voice_bound(&b, p2, call, sizeof call, out, sizeof out) == 0);
    cbq_voice_bound(&b, p2, refused, sizeof refused, out, sizeof out);
    b.client[two].used = 0;                                                               /* given back: the next one starts afresh */
    assert(cbq_client_alloc(&b, 0, 9) == two && !b.client[two].refused);

    srand(1);
    for (int i = 0; i < 1000000; i++) {
        uint32_t n = (uint32_t)rand() % 40u;
        uint8_t *d = malloc(n ? n : 1);
        for (uint32_t k = 0; k < n; k++) d[k] = (uint8_t)rand();
        if (n > 6) { d[0] = i & 1 ? 0 : 4; d[3] = i & 1 ? 0x3b : 0x2e; d[4] = 0; d[5] = (uint8_t)(rand() % 40); d[6] = 0; }
        (void)cbv_set_mute(0xe1, d, n);
        (void)cbv_calls(9, d, n, &states);
        if (n > 6 && i % 3 == 0) { d[0] = 2; d[3] = i & 1 ? 0x44 : 0x2f; }
        const uint32_t w = cbq_voice_bound(&b, p2, d, n, out, sizeof out);
        assert(w == 0 || w == CBQ_NOT_ITS_CALL || w == sizeof none);
        free(d);
    }
    puts("bb_voice_test: ok");
    return 0;
}
