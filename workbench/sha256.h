/*
 * SHA-256 for the tests of what the kernel derives with its own (passcode_test.c, credential_test.c): slow and plain, of
 * messages of up to 500 bytes.
 */
#ifndef HAKIOS_WORKBENCH_SHA256_H
#define HAKIOS_WORKBENCH_SHA256_H

#include <stdint.h>
#include <string.h>

static inline uint32_t
turn(uint32_t x, int n)
{
	return x >> n | x << (32 - n);
}

static void
sha256(const uint8_t *message, size_t length, uint8_t out[32])
{
	static uint32_t k[64];
	uint32_t h[8];
	uint8_t text[512] = { 0 };
	size_t total = (length + 9 + 63) / 64 * 64, count = 0;

	/* (the constants are the first 32 bits of the fractions of the primes' square and cube roots) */
	for (uint32_t prime = 2; count < 64; prime++) {
		int is = 1;

		for (uint32_t d = 2; d * d <= prime; d++) {
			is &= prime % d != 0;
		}
		if (!is) {
			continue;
		}
		for (int cube = 0; cube < 2; cube++) {
			unsigned __int128 low = 0, high = (unsigned __int128)1 << 40;

			/* the root times 2^32, by halving */
			while (high - low > 1) {
				unsigned __int128 middle = (low + high) / 2, power = middle * middle;
				int over = cube ? power * middle > (unsigned __int128)prime << 96 : power > (unsigned __int128)prime << 64;

				if (over) {
					high = middle;
				} else {
					low = middle;
				}
			}
			if (cube) {
				k[count] = (uint32_t)low;
			} else if (count < 8) {
				h[count] = (uint32_t)low;
			}
		}
		count++;
	}
	memcpy(text, message, length);
	text[length] = 0x80;
	for (int i = 0; i < 8; i++) {
		text[total - 1 - i] = (uint8_t)((uint64_t)length * 8 >> (8 * i));
	}
	for (size_t block = 0; block < total; block += 64) {
		uint32_t w[64], s[8];

		for (int i = 0; i < 16; i++) {
			const uint8_t *b = text + block + 4 * i;

			w[i] = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
		}
		for (int i = 16; i < 64; i++) {
			w[i] = w[i - 16] + (turn(w[i - 15], 7) ^ turn(w[i - 15], 18) ^ w[i - 15] >> 3) + w[i - 7] +
			    (turn(w[i - 2], 17) ^ turn(w[i - 2], 19) ^ w[i - 2] >> 10);
		}
		memcpy(s, h, sizeof(s));
		for (int i = 0; i < 64; i++) {
			uint32_t a = s[7] + (turn(s[4], 6) ^ turn(s[4], 11) ^ turn(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + k[i] + w[i];
			uint32_t b = (turn(s[0], 2) ^ turn(s[0], 13) ^ turn(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));

			memmove(s + 1, s, 7 * sizeof(s[0]));
			s[4] += a;
			s[0] = a + b;
		}
		for (int i = 0; i < 8; i++) {
			h[i] += s[i];
		}
	}
	for (int i = 0; i < 32; i++) {
		out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
	}
}

#endif /* HAKIOS_WORKBENCH_SHA256_H */
