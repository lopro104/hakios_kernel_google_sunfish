/*
 * The screen's passcode, apart from any hardware or file, so that the host tests it (workbench/passcode_test.c): whether
 * there is one, whether the screen is locked, the check of a try, the waiting after wrong ones, and the record that is
 * kept of all that.
 *
 * What it is and is not. On Apple's hardware the Secure Enclave mixes the passcode into the keys the data is encrypted
 * with. There is no such thing here and the data volume is not encrypted: this passcode keeps somebody who picks the
 * phone up out of the screen, and nobody who reads its flash out of anything. The passcode is not kept, only what
 * PBKDF2 makes of it with a salt; a short one is quickly found from that by trying them all, so the record is for root's
 * eyes only -- and whoever is root needs no passcode.
 *
 * The record is one line of a fixed length, so that writing a new one over it changes one block of the file:
 *   "HKPC1 none"  or  "HKPC1 ROUNDS SALT KEY FAILURES", filled up with spaces and ended with a newline.
 * The wrong tries are in it, or a restart would be the way around the counting.
 *
 * Times are seconds of a clock that only grows, the phone's sleep included.
 *
 * The idea of a check kept beside the key store, with nothing encrypted, is the Redmi Note 9 Pro port's
 * (DenialOfGravity/ios-redfin, sweet_passcode.c, MIT); this is written anew.
 */
#ifndef HAKIOS_PASSCODE_CORE_H
#define HAKIOS_PASSCODE_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PASSCODE_SALT           16
#define PASSCODE_KEY            32
#define PASSCODE_LONGEST        128     /* bytes of a passcode */
#define PASSCODE_ROUNDS         100000
#define PASSCODE_ROUNDS_LEAST   1000
#define PASSCODE_ROUNDS_MOST    10000000
#define PASSCODE_RECORD         160     /* bytes of the record */
#define PASSCODE_KEYS_STAY    10       /* seconds */
#define PASSCODE_WAIT_RESTART   60      /* seconds to wait after a restart, at most */
#define PASSCODE_FAILURES_TOLD  9       /* iOS is told of no more: from ten on it takes the phone for one to be erased */

enum passcode_known {
	PASSCODE_UNREAD = 0,            /* the data volume is not there yet */
	PASSCODE_NONE,
	PASSCODE_SET,
};

/* the state flags iOS reads (aks_get_lock_state) */
#define PASSCODE_FLAG_LOCKED    0x1
#define PASSCODE_FLAG_NONE      0x2
#define PASSCODE_FLAG_UNLOCKED_ONCE 0x4 /* always told: nothing here waits for the first unlock */
/* its lock state */
#define PASSCODE_LOCK_OPEN      0
#define PASSCODE_LOCK_LOCKED    1
#define PASSCODE_LOCK_NONE      3

struct passcode {
	enum passcode_known known;
	bool locked;
	uint64_t locked_at;             /* seconds; 0: since the phone started */
	uint32_t rounds;
	uint8_t salt[PASSCODE_SALT];
	uint8_t key[PASSCODE_KEY];
	uint32_t failures;              /* wrong tries since the last right one */
	uint64_t wait_until;            /* no try before this */
};

/*
 * How long the next try has to wait after so many wrong ones. This is the table SpringBoard goes by on a phone without a
 * Secure Enclave (SBFUserAuthenticationModelJournaledDefaults): it counts and waits by itself there and does not ask how
 * long is left, so a longer wait here would refuse the right passcode while the screen asks for it. After the eleventh
 * SpringBoard gives the phone up for good; this does not.
 */
static inline uint32_t
passcode_wait_after(uint32_t failures)
{
	static const uint16_t minutes[] = { 0, 0, 0, 0, 0, 0, 1, 5, 15, 60 };

	return 60u * (failures < 10 ? minutes[failures] : 60u);
}

static inline uint32_t
passcode_wait_left(const struct passcode *p, uint64_t now)
{
	return p->known == PASSCODE_SET && p->wait_until > now ? (uint32_t)(p->wait_until - now) : 0;
}

static inline bool
passcode_is_locked(const struct passcode *p)
{
	return p->known == PASSCODE_SET && p->locked;
}

/*
 * Whether the keychain items that are only for an open phone are out of reach. As on Apple's phones a little after the
 * screen was locked, so that an app can still put away what it was at.
 */
static inline bool
passcode_keys_shut(const struct passcode *p, uint64_t now)
{
	return passcode_is_locked(p) && (p->locked_at == 0 || now - p->locked_at >= PASSCODE_KEYS_STAY);
}

static inline uint32_t
passcode_flags(const struct passcode *p)
{
	return PASSCODE_FLAG_UNLOCKED_ONCE | (p->known != PASSCODE_SET ? PASSCODE_FLAG_NONE : p->locked ? PASSCODE_FLAG_LOCKED : 0);
}

static inline uint32_t
passcode_lock_state(const struct passcode *p)
{
	return p->known != PASSCODE_SET ? PASSCODE_LOCK_NONE : p->locked ? PASSCODE_LOCK_LOCKED : PASSCODE_LOCK_OPEN;
}

static inline uint32_t
passcode_failures_told(const struct passcode *p)
{
	return p->known != PASSCODE_SET ? 0 : p->failures < PASSCODE_FAILURES_TOLD ? p->failures : PASSCODE_FAILURES_TOLD;
}

/* Whether two keys are the same, in a time that does not tell where they differ. */
static inline bool
passcode_same_key(const uint8_t *a, const uint8_t *b)
{
	uint8_t difference = 0;

	for (size_t i = 0; i < PASSCODE_KEY; i++) {
		difference |= a[i] ^ b[i];
	}
	return difference == 0;
}

/* What a try comes to; unlock: a right one opens the screen as well. */
static inline void
passcode_tried(struct passcode *p, bool right, bool unlock, uint64_t now)
{
	if (right) {
		p->failures = 0;
		p->wait_until = 0;
		if (unlock) {
			p->locked = false;
		}
		return;
	}
	if (p->failures < 1000) {
		p->failures++;
	}
	p->wait_until = now + passcode_wait_after(p->failures);
}

/*
 * PBKDF2 for one key's length: the first block is the whole of it. hmac(keyed, message, length, out) is HMAC-SHA-256
 * with the passcode as its key, which the caller has put into keyed. out holds PASSCODE_KEY bytes.
 */
typedef void (*passcode_hmac)(const void *keyed, const uint8_t *message, size_t length, uint8_t *out);

static inline void
passcode_derive(passcode_hmac hmac, const void *keyed, const uint8_t *salt, uint32_t rounds, uint8_t *out)
{
	uint8_t first[PASSCODE_SALT + 4], block[PASSCODE_KEY], next[PASSCODE_KEY];

	for (size_t i = 0; i < PASSCODE_SALT; i++) {
		first[i] = salt[i];
	}
	first[PASSCODE_SALT] = first[PASSCODE_SALT + 1] = first[PASSCODE_SALT + 2] = 0;
	first[PASSCODE_SALT + 3] = 1;
	hmac(keyed, first, sizeof(first), block);
	for (size_t i = 0; i < PASSCODE_KEY; i++) {
		out[i] = block[i];
	}
	for (uint32_t round = 1; round < rounds; round++) {
		hmac(keyed, block, PASSCODE_KEY, next);
		for (size_t i = 0; i < PASSCODE_KEY; i++) {
			block[i] = next[i];
			out[i] ^= next[i];
		}
	}
}

/* ---- the record ---- */

static inline size_t
passcode_put_number(char *text, size_t at, uint32_t number)
{
	char digits[10];
	size_t count = 0;

	do {
		digits[count++] = (char)('0' + number % 10);
		number /= 10;
	} while (number != 0);
	while (count > 0) {
		text[at++] = digits[--count];
	}
	return at;
}

static inline size_t
passcode_put_bytes(char *text, size_t at, const uint8_t *bytes, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		text[at++] = "0123456789abcdef"[bytes[i] >> 4];
		text[at++] = "0123456789abcdef"[bytes[i] & 15];
	}
	return at;
}

static inline void
passcode_to_record(const struct passcode *p, char text[PASSCODE_RECORD])
{
	static const char none[] = "HKPC1 none";
	size_t at = 0;

	for (at = 0; at < PASSCODE_RECORD; at++) {
		text[at] = ' ';
	}
	text[PASSCODE_RECORD - 1] = '\n';
	for (at = 0; at < 6; at++) {
		text[at] = none[at];
	}
	if (p->known != PASSCODE_SET) {
		for (; at < sizeof(none) - 1; at++) {
			text[at] = none[at];
		}
		return;
	}
	at = passcode_put_number(text, at, p->rounds) + 1;
	at = passcode_put_bytes(text, at, p->salt, PASSCODE_SALT) + 1;
	at = passcode_put_bytes(text, at, p->key, PASSCODE_KEY) + 1;
	(void)passcode_put_number(text, at, p->failures);
}

static inline bool
passcode_get_number(const char *text, size_t *at, uint32_t most, uint32_t *number)
{
	uint32_t value = 0;
	size_t start = *at;

	while (text[*at] >= '0' && text[*at] <= '9' && value <= most) {
		value = value * 10 + (uint32_t)(text[(*at)++] - '0');
	}
	*number = value;
	return *at > start && value <= most && text[(*at)++] == ' ';
}

static inline bool
passcode_get_bytes(const char *text, size_t *at, uint8_t *bytes, size_t count)
{
	for (size_t i = 0; i < 2 * count; i++) {
		char c = text[(*at)++];
		int value = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;

		if (value < 0) {
			return false;
		}
		bytes[i / 2] = (uint8_t)(i & 1 ? bytes[i / 2] | value : value << 4);
	}
	return text[(*at)++] == ' ';
}

/*
 * The phone started and this is its record: with a passcode the screen starts locked, and what was still to be waited
 * after wrong tries is waited anew. False: not a record (then there is no passcode -- a file damaged by a crash must not
 * shut the owner out for ever, and nobody but root can damage it on purpose). An empty file is one too: a crash before
 * the first record was in it.
 */
static inline bool
passcode_from_record(struct passcode *p, const char *text, size_t length, uint64_t now)
{
	static const char head[] = "HKPC1 ", none[] = "none ";
	struct passcode read = { .known = PASSCODE_SET, .locked = true };
	size_t at = sizeof(head) - 1, i;
	uint32_t wait;

	*p = (struct passcode){ .known = PASSCODE_NONE };
	if (length == 0) {
		return true;
	}
	if (length < PASSCODE_RECORD || text[PASSCODE_RECORD - 1] != '\n') {
		return false;
	}
	for (i = 0; i < sizeof(head) - 1; i++) {
		if (text[i] != head[i]) {
			return false;
		}
	}
	for (i = 0; i < sizeof(none) - 1 && text[at + i] == none[i]; i++) {
	}
	if (i == sizeof(none) - 1) {
		return true;
	}
	/* (each stops at the first character that does not belong, the newline at the latest) */
	if (!passcode_get_number(text, &at, PASSCODE_ROUNDS_MOST, &read.rounds) || read.rounds < PASSCODE_ROUNDS_LEAST ||
	    at + 2 * PASSCODE_SALT + 1 + 2 * PASSCODE_KEY + 1 + 2 > PASSCODE_RECORD ||
	    !passcode_get_bytes(text, &at, read.salt, PASSCODE_SALT) || !passcode_get_bytes(text, &at, read.key, PASSCODE_KEY) ||
	    !passcode_get_number(text, &at, 1000, &read.failures)) {
		return false;
	}
	/* SpringBoard keeps when its own wait ends, which may be long over: no more here than a restart takes anyway */
	wait = passcode_wait_after(read.failures);
	read.wait_until = now + (wait < PASSCODE_WAIT_RESTART ? wait : PASSCODE_WAIT_RESTART);
	*p = read;
	return true;
}

#endif /* HAKIOS_PASSCODE_CORE_H */
