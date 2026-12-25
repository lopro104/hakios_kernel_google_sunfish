/*
 * How a passcode travels between a program and Apple's credential manager in a context's data ("extractable" ones, as
 * Settings keeps the one typed into its page): sealed with a key both make from the context's name and a seed the
 * credential manager gave out for it, apart from the kernel, so that the host tests it (workbench/credential_test.c).
 *
 *	key  = HKDF-SHA-256(salt: the context's 16 bytes, secret: the seed's 32, info: "acm_transport"), 32 bytes
 *	blob = 2 (the form's version), a nonce of 16 bytes, the passcode under AES-256-GCM, its tag of 16 bytes
 *
 * It keeps the passcode out of messages between programs, no more: who has the context can ask for the seed. The form was
 * first worked out by the MinimalAppleACM contributors (TongHuaQWQ, BSD-2-Clause-Patent); this is written anew after
 * their description and Apple's ACMEncryptDataEx. The kernel's own cryptography has no GCM, and these are a few dozen
 * bytes once in a while: a bit at a time is fast enough, and takes no table that depends on the key.
 */
#ifndef HAKIOS_CREDENTIAL_SEAL_H
#define HAKIOS_CREDENTIAL_SEAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define CREDENTIAL_SEED         32
#define CREDENTIAL_SEAL_VERSION 2
#define CREDENTIAL_SEAL_NONCE   16
#define CREDENTIAL_SEAL_TAG     16
#define CREDENTIAL_SEAL_MORE    (1 + CREDENTIAL_SEAL_NONCE + CREDENTIAL_SEAL_TAG)       /* longer than the passcode */

/* what the kernel, or the host's test, brings */
struct credential_crypto {
	void (*hmac_sha256)(const uint8_t *key, size_t key_length, const uint8_t *message, size_t length, uint8_t out[32]);
	void (*aes256)(const uint8_t key[32], const uint8_t in[16], uint8_t out[16]);           /* one block, encrypted */
};

static inline void
credential_wipe(void *bytes, size_t length)
{
	volatile uint8_t *at = (volatile uint8_t *)bytes;

	while (length-- > 0) {
		*at++ = 0;
	}
}

/* sum = (sum ^ block) * h, in GCM's field; a short block counts as filled up with zeroes */
static inline void
credential_ghash(uint8_t sum[16], const uint8_t h[16], const uint8_t *block, size_t length)
{
	uint8_t v[16], z[16] = { 0 };

	for (size_t i = 0; i < length; i++) {
		sum[i] ^= block[i];
	}
	memcpy(v, h, 16);
	for (unsigned bit = 0; bit < 128; bit++) {
		uint8_t take = (uint8_t)(0u - ((sum[bit / 8] >> (7 - bit % 8)) & 1u));
		uint8_t low = (uint8_t)(0u - (v[15] & 1u));

		for (size_t i = 0; i < 16; i++) {
			z[i] ^= v[i] & take;
		}
		for (size_t i = 15; i > 0; i--) {
			v[i] = (uint8_t)((v[i] >> 1) | (v[i - 1] << 7));
		}
		v[0] = (uint8_t)((v[0] >> 1) ^ (low & 0xe1));
	}
	memcpy(sum, z, 16);
	credential_wipe(v, sizeof(v));
	credential_wipe(z, sizeof(z));
}

static inline void
credential_ghash_bits(uint8_t sum[16], const uint8_t h[16], uint64_t bytes)
{
	uint8_t block[16] = { 0 };

	for (unsigned i = 0; i < 8; i++) {
		block[15 - i] = (uint8_t)((bytes * 8) >> (8 * i));
	}
	credential_ghash(sum, h, block, 16);
}

/* AES-256-GCM with a nonce of 16 bytes and nothing said beside: in to out (which may be the same), and the tag of what is
 * sealed: of out when sealing, of in when opening. */
static inline void
credential_gcm(const struct credential_crypto *crypto, const uint8_t key[32], const uint8_t nonce[CREDENTIAL_SEAL_NONCE],
    bool sealing, const uint8_t *in, size_t length, uint8_t *out, uint8_t tag[CREDENTIAL_SEAL_TAG])
{
	uint8_t h[16] = { 0 }, first[16] = { 0 }, count[16], pad[16], sum[16] = { 0 };

	crypto->aes256(key, h, h);
	credential_ghash(first, h, nonce, CREDENTIAL_SEAL_NONCE);
	credential_ghash_bits(first, h, CREDENTIAL_SEAL_NONCE);
	memcpy(count, first, 16);
	for (size_t at = 0; at < length; at += 16) {
		size_t part = length - at < 16 ? length - at : 16;

		for (int i = 15; i >= 12 && ++count[i] == 0; i--) {
		}
		crypto->aes256(key, count, pad);
		if (!sealing) {
			credential_ghash(sum, h, in + at, part);
		}
		for (size_t i = 0; i < part; i++) {
			out[at + i] = in[at + i] ^ pad[i];
		}
		if (sealing) {
			credential_ghash(sum, h, out + at, part);
		}
	}
	credential_ghash_bits(sum, h, length);
	crypto->aes256(key, first, pad);
	for (size_t i = 0; i < CREDENTIAL_SEAL_TAG; i++) {
		tag[i] = sum[i] ^ pad[i];
	}
	credential_wipe(h, sizeof(h));
	credential_wipe(first, sizeof(first));
	credential_wipe(pad, sizeof(pad));
}

static inline void
credential_seal_key(const struct credential_crypto *crypto, const uint8_t id[16], const uint8_t seed[CREDENTIAL_SEED],
    uint8_t key[32])
{
	static const uint8_t info[] = "acm_transport\x01";      /* (and HKDF's number of its first block) */
	uint8_t extracted[32];

	crypto->hmac_sha256(id, 16, seed, CREDENTIAL_SEED, extracted);
	crypto->hmac_sha256(extracted, sizeof(extracted), info, sizeof(info) - 1, key);
	credential_wipe(extracted, sizeof(extracted));
}

/* length + CREDENTIAL_SEAL_MORE bytes into blob */
static inline void
credential_seal(const struct credential_crypto *crypto, const uint8_t id[16], const uint8_t seed[CREDENTIAL_SEED],
    const uint8_t nonce[CREDENTIAL_SEAL_NONCE], const uint8_t *plain, size_t length, uint8_t *blob)
{
	uint8_t key[32];

	credential_seal_key(crypto, id, seed, key);
	blob[0] = CREDENTIAL_SEAL_VERSION;
	memcpy(blob + 1, nonce, CREDENTIAL_SEAL_NONCE);
	credential_gcm(crypto, key, nonce, true, plain, length, blob + 1 + CREDENTIAL_SEAL_NONCE,
	    blob + 1 + CREDENTIAL_SEAL_NONCE + length);
	credential_wipe(key, sizeof(key));
}

/* length - CREDENTIAL_SEAL_MORE bytes into plain; false, and nothing there, when it was not sealed so or not for this */
static inline bool
credential_unseal(const struct credential_crypto *crypto, const uint8_t id[16], const uint8_t seed[CREDENTIAL_SEED],
    const uint8_t *blob, size_t length, uint8_t *plain)
{
	uint8_t key[32], tag[CREDENTIAL_SEAL_TAG], wrong = 0;

	if (length < CREDENTIAL_SEAL_MORE || blob[0] != CREDENTIAL_SEAL_VERSION) {
		return false;
	}
	length -= CREDENTIAL_SEAL_MORE;
	credential_seal_key(crypto, id, seed, key);
	credential_gcm(crypto, key, blob + 1, false, blob + 1 + CREDENTIAL_SEAL_NONCE, length, plain, tag);
	for (size_t i = 0; i < CREDENTIAL_SEAL_TAG; i++) {
		wrong |= tag[i] ^ blob[1 + CREDENTIAL_SEAL_NONCE + length + i];
	}
	if (wrong != 0) {
		credential_wipe(plain, length);
	}
	credential_wipe(key, sizeof(key));
	credential_wipe(tag, sizeof(tag));
	return wrong == 0;
}

#endif /* HAKIOS_CREDENTIAL_SEAL_H */
