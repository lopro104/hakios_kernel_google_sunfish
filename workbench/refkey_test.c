/*
 * The keychain's keys with a condition (drivers/iokit/refkey_core.h, used by MiniAppleKeyStore.cpp), run as a host
 * program against the kernel's own header: requests as Apple's libaks writes them, and above all when a secret must not
 * come out.
 *
 *   refkey_test SCENARIO      one scenario a process
 */
#define _GNU_SOURCE            /* memmem */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "iokit/refkey_core.h"
#include "aes256.h"
#include "sha256.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define ROOM 16384
#define SECRET "the secret of an app"

/* { "acl": { "od": { "cpo": "DeviceOwnerAuthentication" }, "oe": true, "odel": true } } */
static const uint8_t owner_reads[] = "\x31\x47\x30\x45\x0c\x03" "acl" "\x31\x3e"
    "\x30\x28\x0c\x02" "od" "\x31\x22\x30\x20\x0c\x03" "cpo" "\x0c\x19" "DeviceOwnerAuthentication"
    "\x30\x07\x0c\x02" "oe" "\x01\x01\xff" "\x30\x09\x0c\x04" "odel" "\x01\x01\xff";

static bool passcode = true, locked, right;
static uint8_t request[ROOM], answer[ROOM], blob[2048], sealed[ROOM];
static size_t got, blob_length, sealed_length;
static const uint8_t *got_at;
static const uint8_t context[16] = { 1, 2, 3 };

static void
hmac(const uint8_t *key, size_t key_length, const uint8_t *message, size_t length, uint8_t out[32])
{
	uint8_t *inner = calloc(1, 64 + length + 1), outer[64 + 32] = { 0 };

	memcpy(inner, key, key_length);
	memcpy(outer, key, key_length);
	for (int i = 0; i < 64; i++) {
		inner[i] ^= 0x36;
		outer[i] ^= 0x5c;
	}
	if (length > 0) {
		memcpy(inner + 64, message, length);
	}
	sha256(inner, 64 + length, outer + 64);
	sha256(outer, sizeof(outer), out);
	free(inner);
}

/* the credential manager's side: here only whether the context is the one the passcode was found right in */
static bool
is_met(const uint8_t *id, struct der condition)
{
	switch (credential_condition_needs(condition, false)) {
	case CREDENTIAL_NEEDS_NOTHING:
		return true;
	case CREDENTIAL_NEEDS_PASSCODE:
		return right && id != NULL && memcmp(id, context, sizeof(context)) == 0;
	default:
		return false;
	}
}

static int32_t
ask_in(const uint8_t *bytes, size_t length, size_t room)
{
	static const struct credential_crypto crypto = { .hmac_sha256 = hmac, .aes256 = aes256 };
	static uint8_t seed;
	uint8_t random[REFKEY_ID + CREDENTIAL_SEAL_NONCE], *in = malloc(length + 1), *to = malloc(room + 1);
	struct refkey_host host = { .passcode = passcode, .locked = locked, .met = is_met, .random = random, .crypto = &crypto };
	struct der_out out = { .bytes = to + 1, .at = room };
	int32_t error;

	memset(random, ++seed, sizeof(random));
	random[REFKEY_ID] = 0x55;
	memcpy(in + 1, bytes, length);
	error = refkey_request(&host, in + 1, length, &out);
	got = error == 0 ? room - out.at : 0;
	memcpy(answer, to + 1 + out.at, got);
	got_at = answer;
	free(in);
	free(to);
	return error;
}

/* a request: the operation, a key or what is to be one, data, the context's name */
static size_t
write_request(const char *operation, const void *data, size_t data_length, bool raw, const uint8_t *id, const uint8_t *external,
    size_t external_length, uint32_t class_)
{
	struct der_out out = { .bytes = request, .at = sizeof(request) };
	size_t end;

	if (operation[0] == 'o' && operation[1] == 'c') {
		der_put_number(&out, "bc", class_);
		der_put_number(&out, "kt", 0);
		if (external != NULL) {
			end = out.at;
			der_put(&out, external, external_length);
			der_put_name(&out, "ed", end);
		}
	} else {
		end = out.at;
		der_put(&out, blob, blob_length);
		der_put_name(&out, "rk", end);
	}
	if (id != NULL) {
		end = out.at;
		der_put(&out, id, 16);
		der_put_head(&out, DER_OCTETS, 16);
		der_put_name(&out, "acmh", end);
	}
	if (data != NULL) {
		end = out.at;
		der_put(&out, data, data_length);
		if (!raw) {
			der_put_head(&out, DER_OCTETS, data_length);
		}
		der_put_name(&out, "d", end);
	}
	end = out.at;
	der_put(&out, operation, strlen(operation));
	der_put_head(&out, DER_TEXT, strlen(operation));
	der_put_name(&out, "o", end);
	der_put_head(&out, DER_SET, sizeof(request) - out.at);
	CHECK(!out.full, "the test's request does not fit");
	memmove(request, request + out.at, sizeof(request) - out.at);
	return sizeof(request) - out.at;
}

static int32_t
make(const uint8_t *external, size_t length, uint32_t class_)
{
	int32_t error = ask_in(request, write_request("oc", NULL, 0, false, NULL, external, length, class_), ROOM);

	memcpy(blob, answer, got);
	blob_length = got;
	return error;
}

static int32_t
store(const char *secret, size_t length)
{
	int32_t error = ask_in(request, write_request("oe", secret, length, false, NULL, NULL, 0, 0), ROOM);

	memcpy(sealed, answer, got);
	sealed_length = got;
	return error;
}

static int32_t
fetch(const uint8_t *id)
{
	return ask_in(request, write_request("od", sealed, sealed_length, true, id, NULL, 0, 0), ROOM);
}

static bool
is_secret(void)
{
	struct der inside;

	return der_only((struct der){ answer, got }, DER_OCTETS, &inside) && inside.length == strlen(SECRET) &&
	       memcmp(inside.bytes, SECRET, inside.length) == 0;
}

/* Stored freely, read only with the owner's passcode, in the context it was found right in. */
static void
owner(void)
{
	static const uint8_t other[16] = { 9 };
	struct der ed;

	CHECK(make(owner_reads, sizeof(owner_reads) - 1, 12) == 0, "no key");
	CHECK(der_find((struct der){ blob, blob_length }, "ed", &ed) && ed.length == sizeof(owner_reads) - 1 &&
	    memcmp(ed.bytes, owner_reads, ed.length) == 0, "the condition does not come back as it was");
	CHECK(store(SECRET, strlen(SECRET)) == 0, "not stored");
	CHECK(memmem(sealed, sealed_length, "secret", 6) == NULL, "stored as it is");
	CHECK(fetch(NULL) == REFKEY_ASK && fetch(context) == REFKEY_ASK, "read without the owner");
	right = true;
	CHECK(fetch(other) == REFKEY_ASK && fetch(NULL) == REFKEY_ASK, "read in another context");
	CHECK(fetch(context) == 0 && is_secret(), "the owner cannot read it");
	CHECK(ask_in(request, write_request("odel", NULL, 0, false, NULL, NULL, 0, 0), ROOM) == 0 && got == 0, "not thrown away");
	CHECK(ask_in(request, write_request("ouw", sealed, sealed_length, true, context, NULL, 0, 0), ROOM) == 0 && is_secret(), "unwrap");
	CHECK(ask_in(request, write_request("osgn", sealed, sealed_length, true, context, NULL, 0, 0), ROOM) == REFKEY_UNSUPPORTED, "signs");
}

/* When a class may be used; and no key that needs a passcode without one. */
static void
classes(void)
{
	static const uint32_t open_only[] = { 6, 9, 12 }, always[] = { 7, 8, 10, 11 };

	right = true;
	for (int i = 0; i < 3; i++) {
		locked = false;
		CHECK(make(NULL, 0, open_only[i]) == 0 && store(SECRET, strlen(SECRET)) == 0 && fetch(NULL) == 0 && is_secret(),
		    "class %u", open_only[i]);
		locked = true;
		CHECK(fetch(context) == REFKEY_LOCKED && store("x", 1) == REFKEY_LOCKED, "class %u while locked", open_only[i]);
	}
	for (int i = 0; i < 4; i++) {
		CHECK(make(NULL, 0, always[i]) == 0 && store(SECRET, strlen(SECRET)) == 0 && fetch(NULL) == 0 && is_secret(),
		    "class %u while locked", always[i]);
	}
	locked = false;
	passcode = false;
	CHECK(make(NULL, 0, 12) == REFKEY_UNAVAILABLE && make(NULL, 0, 9) == 0 && make(NULL, 0, 40) == 0, "without a passcode");
	CHECK(make(NULL, 0, 3) == REFKEY_BAD && make(NULL, 0, 0x7fffffff) == REFKEY_BAD, "a class there is not");
}

/* Conditions this phone cannot keep: said when the key is made, not when the secret is wanted back. */
static void
cannot(void)
{
	static const uint8_t password[] = "\x31\x0f\x30\x0d\x0c\x03" "acl" "\x31\x06\x30\x04\x0c\x02" "prp";
	static const uint8_t prp[] = "\x31\x13\x30\x11\x0c\x03" "acl" "\x31\x0a\x30\x08\x0c\x03" "prp" "\x01\x01\xff";
	static const uint8_t strange[] = "\x31\x1c\x30\x1a\x0c\x03" "acl" "\x31\x13\x30\x11\x0c\x02" "od" "\x31\x0b\x30\x09\x0c\x04" "cxxx" "\x01\x01\xff";
	static const uint8_t never[] = "\x31\x12\x30\x10\x0c\x03" "acl" "\x31\x09\x30\x07\x0c\x02" "od" "\x01\x01\x00";
	static const uint8_t wild[] = "\x31\x13\x30\x11\x0c\x03" "acl" "\x31\x0a\x30\x08\x0c\x03" "pcm" "\x01\x01\xff";
	static const uint8_t nothing[] = "\x31\x09\x30\x07\x0c\x03" "acl" "\x31\x00";

	right = true;
	CHECK(make(password, sizeof(password) - 1, 9) < 0, "broken");
	CHECK(make(prp, sizeof(prp) - 1, 9) == REFKEY_UNAVAILABLE, "a password of the app's own");
	CHECK(make(strange, sizeof(strange) - 1, 9) == REFKEY_UNAVAILABLE, "a condition nobody knows");
	CHECK(make(wild, sizeof(wild) - 1, 9) == REFKEY_UNAVAILABLE, "something else that is asked for");
	CHECK(make(never, sizeof(never) - 1, 9) == 0 && store("x", 1) == REFKEY_UNAVAILABLE, "an operation not named");
	CHECK(make(nothing, sizeof(nothing) - 1, 9) == 0 && store(SECRET, strlen(SECRET)) == 0 && fetch(NULL) == 0 && is_secret(), "no condition");
}

/* A byte changed anywhere, in the key or in what was sealed; another key; the condition taken off. */
static void
changed(void)
{
	uint8_t kept[sizeof(blob)];
	size_t length, open = 0;

	right = true;
	CHECK(make(owner_reads, sizeof(owner_reads) - 1, 9) == 0 && store(SECRET, strlen(SECRET)) == 0, "no key");
	for (size_t at = 0; at < blob_length; at++) {
		for (int bit = 0; bit < 8; bit++) {
			blob[at] ^= 1 << bit;
			open += fetch(context) == 0;
			blob[at] ^= 1 << bit;
		}
	}
	CHECK(open == 0, "%zu changed keys open it", open);
	for (size_t at = 0; at < sealed_length; at++) {
		sealed[at] ^= 0x10;
		CHECK(fetch(context) != 0 && got == 0, "byte %zu of what was sealed", at);
		sealed[at] ^= 0x10;
	}
	CHECK(fetch(context) == 0 && is_secret(), "not as it was");
	memcpy(kept, blob, length = blob_length);
	CHECK(make(owner_reads, sizeof(owner_reads) - 1, 9) == 0 && fetch(context) == REFKEY_DAMAGED, "another key opens it");
	memcpy(blob, kept, blob_length = length);
	CHECK(fetch(context) == 0 && is_secret(), "the first one does not");
}

/* Requests cut short, with bytes changed, and too little room: nothing read or written beyond (valgrind, the sanitizers). */
static void
lies(void)
{
	static uint8_t whole[ROOM];
	size_t length;

	right = true;
	CHECK(make(owner_reads, sizeof(owner_reads) - 1, 9) == 0 && store(SECRET, strlen(SECRET)) == 0, "no key");
	length = write_request("od", sealed, sealed_length, true, context, NULL, 0, 0);
	memcpy(whole, request, length);
	CHECK(ask_in(whole, length, ROOM) == 0 && is_secret(), "the whole one");
	for (size_t cut = 0; cut < length; cut++) {
		CHECK(ask_in(whole, cut, ROOM) != 0, "cut to %zu", cut);
	}
	for (size_t at = 0; at < length; at++) {
		for (int to = 0; to < 256; to += 5) {
			uint8_t was = whole[at];

			whole[at] = (uint8_t)to;
			(void)ask_in(whole, length, ROOM);
			whole[at] = was;
		}
	}
	for (size_t room = 0; room < 2 + strlen(SECRET); room++) {
		CHECK(ask_in(whole, length, room) != 0, "into %zu bytes", room);
	}
	CHECK(ask_in(whole, length, 2 + strlen(SECRET)) == 0 && is_secret(), "just enough room");
	length = write_request("ocwe", SECRET, strlen(SECRET), false, NULL, owner_reads, sizeof(owner_reads) - 1, 9);
	memcpy(whole, request, length);
	for (size_t room = 0; room < 400; room++) {
		(void)ask_in(whole, length, room);
	}
}

/* Both in one request, and the sizes a length needs more bytes for. */
static void
sizes(void)
{
	static const size_t lengths[] = { 0, 1, 15, 16, 17, 91, 92, 127, 128, 220, 255, 256, 4095, 4096 };
	static char plain[5000];
	struct der pair, first = { NULL, 0 }, second = { NULL, 0 }, whole;
	uint8_t tag;

	memset(plain, 'p', sizeof(plain));
	CHECK(make(NULL, 0, 9) == 0, "no key");
	for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
		struct der inside;

		CHECK(store(plain, lengths[i]) == 0 && fetch(NULL) == 0 && der_only((struct der){ answer, got }, DER_OCTETS, &inside) &&
		    inside.length == lengths[i] && memcmp(inside.bytes, plain, lengths[i]) == 0, "%zu bytes", lengths[i]);
	}
	CHECK(store(plain, 4097) != 0, "too much");
	right = true;
	CHECK(ask_in(request, write_request("ocwe", SECRET, strlen(SECRET), false, NULL, owner_reads, sizeof(owner_reads) - 1, 12), ROOM) == 0 &&
	    der_only((struct der){ answer, got }, DER_SEQUENCE, &pair) && der_next(&pair, &tag, &first, &whole) && tag == DER_OCTETS &&
	    der_next(&pair, &tag, &second, &whole) && tag == DER_OCTETS && pair.length == 0, "both at once");
	memcpy(sealed, first.bytes, sealed_length = first.length);
	memcpy(blob, second.bytes, blob_length = second.length);
	CHECK(fetch(NULL) == REFKEY_ASK && fetch(context) == 0 && is_secret(), "and read again");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "owner", owner }, { "classes", classes }, { "cannot", cannot }, { "changed", changed }, { "lies", lies }, { "sizes", sizes },
	};

	for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			puts(scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
