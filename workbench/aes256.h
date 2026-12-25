/*
 * AES-256, one block encrypted, as FIPS 197 has it: for the tests of what the kernel does with its own
 * (credential_test.c). Slow and plain.
 */
#ifndef HAKIOS_WORKBENCH_AES256_H
#define HAKIOS_WORKBENCH_AES256_H

#include <stdint.h>
#include <string.h>

static inline uint8_t
aes_double(uint8_t x)
{
	return (uint8_t)(x << 1 ^ (x & 0x80 ? 0x1b : 0));
}

static inline uint8_t
aes_substitute(uint8_t x)
{
	uint8_t inverse = 0, turned;

	for (unsigned y = 1; y < 256 && x != 0 && inverse == 0; y++) {
		uint8_t product = 0, power = x;

		for (unsigned bits = y; bits != 0; bits >>= 1, power = aes_double(power)) {
			product ^= bits & 1 ? power : 0;
		}
		if (product == 1) {
			inverse = (uint8_t)y;
		}
	}
	turned = inverse;
	for (int i = 0; i < 4; i++) {
		turned = (uint8_t)(turned << 1 | turned >> 7);
		inverse ^= turned;
	}
	return inverse ^ 0x63;
}

static inline void
aes256(const uint8_t key[32], const uint8_t in[16], uint8_t out[16])
{
	uint8_t keys[240], s[16], t[16], round = 1;

	memcpy(keys, key, 32);
	for (int i = 32; i < 240; i += 4) {
		uint8_t w[4];

		memcpy(w, keys + i - 4, 4);
		if (i % 32 == 0) {
			uint8_t first = w[0];

			w[0] = aes_substitute(w[1]) ^ round;
			w[1] = aes_substitute(w[2]);
			w[2] = aes_substitute(w[3]);
			w[3] = aes_substitute(first);
			round = aes_double(round);
		} else if (i % 32 == 16) {
			for (int j = 0; j < 4; j++) {
				w[j] = aes_substitute(w[j]);
			}
		}
		for (int j = 0; j < 4; j++) {
			keys[i + j] = keys[i - 32 + j] ^ w[j];
		}
	}
	for (int i = 0; i < 16; i++) {
		s[i] = in[i] ^ keys[i];
	}
	for (int turn = 1; turn <= 14; turn++) {
		for (int i = 0; i < 16; i++) {
			t[i] = aes_substitute(s[(i + 4 * (i % 4)) % 16]);
		}
		for (int c = 0; c < 16; c += 4) {
			uint8_t all = t[c] ^ t[c + 1] ^ t[c + 2] ^ t[c + 3];

			for (int i = 0; i < 4; i++) {
				s[c + i] = turn == 14 ? t[c + i] :
				    t[c + i] ^ all ^ aes_double(t[c + i] ^ t[c + (i + 1) % 4]);
			}
		}
		for (int i = 0; i < 16; i++) {
			s[i] ^= keys[16 * turn + i];
		}
	}
	memcpy(out, s, 16);
}

#endif /* HAKIOS_WORKBENCH_AES256_H */
