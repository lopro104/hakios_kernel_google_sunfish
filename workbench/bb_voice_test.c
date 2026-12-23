/* SPDX-License-Identifier: BSD-2-Clause */
/* drivers/iokit/coachz_bb_voice.h: which calls want sound, and iOS's mute button. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

    srand(1);
    for (int i = 0; i < 1000000; i++) {
        uint32_t n = (uint32_t)rand() % 40u;
        uint8_t *b = malloc(n ? n : 1);
        for (uint32_t k = 0; k < n; k++) b[k] = (uint8_t)rand();
        if (n > 6) { b[0] = i & 1 ? 0 : 4; b[3] = i & 1 ? 0x3b : 0x2e; b[4] = 0; b[5] = (uint8_t)(rand() % 40); b[6] = 0; }
        (void)cbv_set_mute(0xe1, b, n);
        (void)cbv_calls(9, b, n, &states);
        free(b);
    }
    puts("bb_voice_test: ok");
    return 0;
}
