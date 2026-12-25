/*
 * The screen's passcode (drivers/board/passcode_core.h, used by drivers/board/passcode.c), run as a host program against
 * the kernel's own header: the key made of it against PBKDF2's published values, the waiting after wrong tries, what iOS
 * is told, and the record that is kept.
 *
 *   passcode_test SCENARIO      one scenario a process
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "board/passcode_core.h"
#include "sha256.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- HMAC-SHA-256 as RFC 2104 has it: slow and plain (the kernel uses its own) ---- */

static void
hmac(const void *keyed, const uint8_t *message, size_t length, uint8_t *out)
{
	uint8_t inner[64 + 128], outer[64 + 32], key[64] = { 0 };

	memcpy(key, keyed, strlen(keyed));
	for (int i = 0; i < 64; i++) {
		inner[i] = key[i] ^ 0x36;
		outer[i] = key[i] ^ 0x5c;
	}
	memcpy(inner + 64, message, length);
	sha256(inner, 64 + length, outer + 64);
	sha256(outer, sizeof(outer), out);
}

/* The key made of a passcode, against Python's hashlib.pbkdf2_hmac('sha256', ...) with a salt of this length. */
static void
key(void)
{
	static const uint8_t salt[] = "sixteen bytes ok", abc[32] = {
		0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
		0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad };
	static const uint8_t one[32] = { 
		0xef, 0x84, 0x0a, 0x35, 0xeb, 0x29, 0x34, 0x3f, 0xe0, 0xe1, 0x5d, 0xa6, 0x12, 0x61, 0x8a, 0x20,
		0x56, 0xc4, 0x85, 0xe9, 0xa5, 0xa4, 0xb5, 0x17, 0x63, 0xda, 0xe4, 0x9c, 0xe9, 0x73, 0x3c, 0x9c }, many[32] = { 
		0x12, 0x25, 0xda, 0x9e, 0x48, 0x36, 0x61, 0xc2, 0xae, 0x16, 0xc6, 0x06, 0x73, 0x4b, 0x93, 0x19,
		0xe6, 0xa9, 0x91, 0xb2, 0x75, 0xde, 0x1e, 0xc7, 0x8c, 0x98, 0xe7, 0x1f, 0x72, 0xf1, 0xdc, 0x49 };
	uint8_t out[32];

	sha256((const uint8_t *)"abc", 3, out);
	CHECK(memcmp(out, abc, 32) == 0, "the test's own SHA-256 is wrong");
	passcode_derive(hmac, "123456", salt, 1, out);
	CHECK(memcmp(out, one, 32) == 0, "one round");
	passcode_derive(hmac, "123456", salt, 1000, out);
	CHECK(memcmp(out, many, 32) == 0, "a thousand rounds");
	CHECK(passcode_same_key(out, many) && !passcode_same_key(out, one), "keys compared");
	out[31] ^= 1;
	CHECK(!passcode_same_key(out, many), "the last bit is not looked at");
}

static struct passcode
some(void)
{
	struct passcode p = { .known = PASSCODE_SET, .rounds = PASSCODE_ROUNDS };

	for (int i = 0; i < PASSCODE_KEY; i++) {
		p.key[i] = (uint8_t)(200 + 3 * i);
		p.salt[i % PASSCODE_SALT] = (uint8_t)(7 * i);
	}
	return p;
}

/* Five wrong tries cost nothing, the ones after them ever more, and a right one clears it all. */
static void
waiting(void)
{
	static const uint32_t minutes[] = { 0, 0, 0, 0, 0, 1, 5, 15, 60, 60, 60 };
	struct passcode p = some();
	uint64_t now = 1000;

	p.locked = true;
	for (unsigned i = 0; i < sizeof(minutes) / sizeof(minutes[0]); i++) {
		passcode_tried(&p, false, true, now);
		CHECK(passcode_wait_left(&p, now) == 60 * minutes[i], "after %u wrong: %u s", i + 1, passcode_wait_left(&p, now));
		CHECK(passcode_failures_told(&p) == (i + 1 < 9 ? i + 1 : 9), "told %u of %u", passcode_failures_told(&p), i + 1);
		CHECK(passcode_is_locked(&p), "a wrong one opened it");
		now += 60 * minutes[i];
		CHECK(passcode_wait_left(&p, now) == 0, "still to wait when it is over");
	}
	passcode_tried(&p, true, false, now);
	CHECK(p.failures == 0 && passcode_wait_left(&p, now) == 0 && passcode_is_locked(&p), "a right one that is not to open");
	passcode_tried(&p, true, true, now);
	CHECK(!passcode_is_locked(&p), "a right one does not open");
	for (int i = 0; i < 5000; i++) {
		passcode_tried(&p, false, true, now);
	}
	CHECK(p.failures == 1000 && passcode_wait_left(&p, now) == 3600, "%u wrong, %u s", p.failures, passcode_wait_left(&p, now));
}

/* What iOS reads: with none, as it always was here. */
static void
told(void)
{
	struct passcode none = { .known = PASSCODE_NONE, .locked = true, .failures = 3, .wait_until = 99 }, p = some();

	CHECK(passcode_flags(&none) == 6 && passcode_lock_state(&none) == 3 && passcode_failures_told(&none) == 0 &&
	    passcode_wait_left(&none, 1) == 0 && !passcode_is_locked(&none), "none");
	none.known = PASSCODE_UNREAD;
	CHECK(passcode_flags(&none) == 6 && passcode_lock_state(&none) == 3, "not read yet");
	CHECK(passcode_flags(&p) == 4 && passcode_lock_state(&p) == 0, "open");
	p.locked = true;
	CHECK(passcode_flags(&p) == 5 && passcode_lock_state(&p) == 1, "locked");
	/* the keychain's items for an open phone: out of reach at once after a start, a little later after a lock */
	p.locked_at = 0;
	CHECK(passcode_keys_shut(&p, 1), "open after a start");
	p.locked_at = 500;
	CHECK(!passcode_keys_shut(&p, 500) && !passcode_keys_shut(&p, 509) && passcode_keys_shut(&p, 510), "the seconds after a lock");
	p.locked = false;
	CHECK(!passcode_keys_shut(&p, 9999) && !passcode_keys_shut(&none, 9999), "shut while open");
	p.locked = true;
}

/* The record: read back as it was written, locked, with no more to wait than a restart takes. */
static void
record(void)
{
	struct passcode p = some(), back;
	char text[PASSCODE_RECORD];

	p.failures = 6;
	passcode_to_record(&p, text);
	CHECK(memchr(text, 0, sizeof(text)) == NULL && text[PASSCODE_RECORD - 1] == '\n', "not a line of text");
	CHECK(passcode_from_record(&back, text, sizeof(text), 5000), "its own record refused");
	CHECK(back.known == PASSCODE_SET && back.locked && back.rounds == p.rounds && back.failures == 6 &&
	    memcmp(back.salt, p.salt, sizeof(p.salt)) == 0 && passcode_same_key(back.key, p.key), "not what was written");
	CHECK(passcode_wait_left(&back, 5000) == 60, "%u s to wait after a restart", passcode_wait_left(&back, 5000));
	p.failures = 1000;
	p.rounds = PASSCODE_ROUNDS_MOST;
	passcode_to_record(&p, text);
	CHECK(passcode_from_record(&back, text, sizeof(text), 0) && back.failures == 1000 && back.rounds == p.rounds &&
	    passcode_wait_left(&back, 0) == 60, "the longest");
	p.known = PASSCODE_NONE;
	passcode_to_record(&p, text);
	CHECK(strncmp(text, "HKPC1 none ", 11) == 0 && memchr(text, 0, sizeof(text)) == NULL, "none is written as something else");
	CHECK(passcode_from_record(&back, text, sizeof(text), 0) && back.known == PASSCODE_NONE, "none");
	CHECK(passcode_from_record(&back, text, 0, 0) && back.known == PASSCODE_NONE, "an empty file");
}

/* Anything else is said to be damaged and leaves no passcode, and nothing past the record is read. */
static void
damaged(void)
{
	struct passcode p = some(), back;
	char text[PASSCODE_RECORD], bad[PASSCODE_RECORD];

	p.failures = 2;
	passcode_to_record(&p, text);
	for (size_t length = 1; length < sizeof(text); length++) {
		CHECK(!passcode_from_record(&back, text, length, 0) && back.known == PASSCODE_NONE, "%zu bytes of it", length);
	}
	for (size_t at = 0; at < sizeof(text); at++) {
		static const char other[] = { 0, ' ', '\n', 'x', '9', (char)0xff };

		for (size_t i = 0; i < sizeof(other); i++) {
			memcpy(bad, text, sizeof(text));
			bad[at] = other[i];
			if (!passcode_from_record(&back, bad, sizeof(bad), 0)) {
				CHECK(back.known == PASSCODE_NONE, "refused at %zu and still set", at);
			}
		}
	}
	memset(bad, '1', sizeof(bad));
	memcpy(bad, "HKPC1 ", 6);
	bad[PASSCODE_RECORD - 1] = '\n';
	CHECK(!passcode_from_record(&back, bad, sizeof(bad), 0), "ones only");
	memcpy(bad, text, sizeof(text));
	memcpy(bad + 6, "000999", 6);
	CHECK(!passcode_from_record(&back, bad, sizeof(bad), 0), "too few rounds");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "key", key }, { "waiting", waiting }, { "told", told }, { "record", record }, { "damaged", damaged },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
