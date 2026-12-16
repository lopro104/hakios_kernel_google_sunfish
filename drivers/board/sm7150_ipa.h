/* The 4a's IPA data path (sm7150_ipa.c). All of it on the modem's service thread. */
#ifndef SM7150_IPA_H
#define SM7150_IPA_H
#include <stdint.h>

int sm7150_ipa_setup(void);             /* the IPA's firmware runs, the modem does not yet */
void sm7150_ipa_modem_ready(void);      /* the QMI handshake is complete */
void sm7150_ipa_modem_gone(void);       /* it crashed */
void sm7150_ipa_poll(void);
void sm7150_ipa_wait(void);              /* polled: let the GSI's interrupt wake the service thread again */
void sm7150_ipa_report(unsigned second);
int coachz_modem_data_send(uint32_t mux, const uint8_t *ip, uint32_t length);
void coachz_modem_data_receiver(void (*receiver)(uint32_t mux, const uint8_t *ip, uint32_t length, uint32_t ip_version));

void sm7150_mpss_wake(void);             /* sm7150_mpss.c: the service thread looks now; from any context */

#endif
