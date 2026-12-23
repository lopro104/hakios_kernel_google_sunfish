/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * The modem's word on calls: QMI VOICE (9), "All Call Status" (indication 0x002e, TLV 0x01) and the answer to "Get All Call
 * Info" (0x002f, TLV 0x10); both an array of calls of 7 bytes: id, state, type, direction, mode, multiparty, line. Layout and
 * numbers from libqmi's data/qmi-service-voice.json and qmi-enums-voice.h. The TLVs with the other party's number are not read.
 */
#ifndef COACHZ_BB_VOICE_H
#define COACHZ_BB_VOICE_H

#include <stdint.h>

#define CBV_SVC_VOICE 9u
#define CBV_ALL_CALL_STATUS 0x2eu
#define CBV_GET_ALL_CALL_INFO 0x2fu

/* Does a call in this state carry sound? One of ours from dialing on (the network's ringing comes as sound), theirs once answered. */
static inline int cbv_has_sound(uint32_t state, uint32_t direction)
{
    if (state == 3u || state == 6u) return 1;                    /* in conversation, on hold */
    if (direction != 1u) return 0;                               /* 1: from this phone */
    return state == 1u || state == 4u || state == 5u || state == 0xbu;   /* dialing, in progress, ringing there */
}

/* -1: not a message about calls (or not a whole one); else whether a call wants sound. *states: the first four calls' states, a byte each. */
static inline int cbv_calls(uint32_t service, const uint8_t *sdu, uint32_t n, uint32_t *states)
{
    if (service != CBV_SVC_VOICE || n < 7u) return -1;
    const uint32_t message = (uint32_t)(sdu[3] | sdu[4] << 8), len = (uint32_t)(sdu[5] | sdu[6] << 8);
    uint32_t want;
    if (sdu[0] == 4u && message == CBV_ALL_CALL_STATUS) want = 0x01u;
    else if (sdu[0] == 2u && message == CBV_GET_ALL_CALL_INFO) want = 0x10u;
    else return -1;
    if (len > n - 7u) return -1;
    *states = 0;
    for (uint32_t at = 7u; at + 3u <= 7u + len;) {
        const uint32_t type = sdu[at], size = (uint32_t)(sdu[at + 1] | sdu[at + 2] << 8);
        const uint8_t *v = sdu + at + 3u;
        if (size > 7u + len - at - 3u) return -1;
        if (type == want) {
            if (size < 1u || 1u + 7u * v[0] > size) return -1;
            int sound = 0;
            for (uint32_t i = 0; i < v[0]; i++) {
                const uint8_t *call = v + 1u + 7u * i;
                if (i < 4u) *states |= (uint32_t)call[1] << (8u * i);
                sound |= cbv_has_sound(call[1], call[3]);
            }
            return sound;
        }
        at += 3u + size;
    }
    return want == 0x10u ? 0 : -1;                               /* the answer names no call: there is none */
}

/*
 * iOS's mute button in a call: a request to Apple's AUDIO service (0xe1, which only Apple's modems have), message 0x3b, TLV 0x01
 * one byte, 1 = muted (CommCenter's QMIAudioRoutingCommandDriver::setVoiceMute(bool), iOS 27.3.1). -1: not that; else muted.
 */
#define CBV_SVC_AUDIO 0xe1u
#define CBV_AUDIO_SET_MUTE 0x3bu
static inline int cbv_set_mute(uint32_t service, const uint8_t *sdu, uint32_t n)
{
    if (service != CBV_SVC_AUDIO || n < 7u || sdu[0] != 0u || (uint32_t)(sdu[3] | sdu[4] << 8) != CBV_AUDIO_SET_MUTE) return -1;
    const uint32_t len = (uint32_t)(sdu[5] | sdu[6] << 8);
    if (len > n - 7u) return -1;
    for (uint32_t at = 7u; at + 3u <= 7u + len;) {
        const uint32_t size = (uint32_t)(sdu[at + 1] | sdu[at + 2] << 8);
        if (size > 7u + len - at - 3u) return -1;
        if (sdu[at] == 0x01u) return size == 1u ? sdu[at + 3u] != 0 : -1;
        at += 3u + size;
    }
    return -1;
}

#endif
