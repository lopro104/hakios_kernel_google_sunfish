/*
 * Stand-ins for Apple's closed kernel extensions: just enough of each for the stock Darwin
 * user space to work on a machine without Apple hardware. The platform expert
 * (GenericARMPE) starts them once the registry is up.
 *
 *   MiniIOSurface.cpp              IOSurface: pixel buffers shared between processes
 *   MiniIOMobileFramebuffer.cpp    IOMobileFramebuffer: the display (the boot framebuffer)
 *   MiniAppleKeyStore.cpp          AppleKeyStore: the keybag, and the screen's passcode
 *   MiniCredentialManager.cpp      AppleCredentialManager: what somebody typed or proved, for LocalAuthentication
 *   MiniIONetworkStack.cpp         IONetworkStack: what configd's interface namer waits for
 *   MiniIOReport.cpp               IOReportHub: what libIOReport reads the drivers' reports through
 */
#ifndef _IOKIT_MINIDRIVERS_H
#define _IOKIT_MINIDRIVERS_H

#include <IOKit/IOService.h>

void MiniIOSurfaceStart(IOService * provider);
void MiniIOMobileFramebufferStart(IOService * provider);
void MiniAppleKeyStoreStart(void);
void MiniCredentialManagerStart(void);
void MiniIONetworkStackStart(void);
void MiniFairPlayStart(void);
void MiniPPMStart(void);         /* MiniPPM.cpp: ApplePPM, CPMS off */
void MiniIOHIDResourceStart(void);
void MiniIOReportStart(void);

/*
 * A passcode typed into a context of the credential manager (sixteen bytes name it): the one there is, or the new one;
 * its length, 0 when there is none. And the word that it was right, which only the key store gives.
 */
size_t MiniCredentialSecret(const uint8_t * id, bool isNew, uint8_t * secret, size_t room);
/* what was typed into it is that there is to be no passcode */
bool MiniCredentialSaysNone(const uint8_t * id);
void MiniCredentialPasscodeWasRight(const uint8_t * id);
/* is a key's condition (DER, as the keychain has it) met in this context (NULL: none)? */
bool MiniCredentialMeets(const uint8_t * id, const uint8_t * condition, size_t length);

/* bsd/dev/board/passcode.c (that folder's headers are not seen from here) */
extern "C" {
int board_passcode_on(void);
/* the flags iOS reads; the lock state: 0 open, 1 locked, 3 no passcode; the wrong tries; the seconds until one is taken */
void board_passcode_state(uint32_t state[4]);
void board_passcode_lock(void);
/* what the keychain keeps for an open phone only is out of reach: some seconds after it was locked */
int board_passcode_keys_shut(void);
/* 0 right, EAUTH wrong, EBUSY to wait first, EINVAL too long */
int board_passcode_check(const void * passcode, uint32_t length, int unlock);
/* later: only prepared, for board_passcode_prepared(): 1 it is the passcode now, 0 nothing comes of it */
int board_passcode_change(const void * old, uint32_t old_length, const void * passcode, uint32_t length, int later);
int board_passcode_prepared(int keep);
void board_passcode_changed(void);      /* MiniAppleKeyStore.cpp */
/* the cryptography of credential_seal.h; aes256: one block, encrypted */
void board_credential_hmac_sha256(const uint8_t * key, size_t key_length, const uint8_t * message, size_t length, uint8_t out[32]);
void board_credential_aes256(const uint8_t key[32], const uint8_t in[16], uint8_t out[16]);
}

#endif /* _IOKIT_MINIDRIVERS_H */
