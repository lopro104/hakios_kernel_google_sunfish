/*
 * What the stand-in for Apple's credential manager keeps (drivers/iokit/credential_core.h, used by
 * MiniCredentialManager.cpp), run as a host program against the kernel's own header: the commands as
 * LocalAuthenticationCore of iOS 27 sends them, and above all what must not get a policy met.
 *
 *   credential_test SCENARIO      one scenario a process
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "iokit/credential_core.h"
#include "aes256.h"
#include "sha256.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static struct credential_store store;
static uint64_t now = 1000000, owner = 1;
static uint8_t out[256];
static size_t got;

static void
hmac(const uint8_t *key, size_t key_length, const uint8_t *message, size_t length, uint8_t out_[32])
{
	uint8_t inner[64 + 64] = { 0 }, outer[64 + 32] = { 0 };

	memcpy(inner, key, key_length);
	memcpy(outer, key, key_length);
	for (int i = 0; i < 64; i++) {
		inner[i] ^= 0x36;
		outer[i] ^= 0x5c;
	}
	memcpy(inner + 64, message, length);
	sha256(inner, 64 + length, outer + 64);
	sha256(outer, sizeof(outer), out_);
}

static const struct credential_crypto crypto = { .hmac_sha256 = hmac, .aes256 = aes256 };

/* A command with its bytes in a piece of memory of just their size, and an answer's of just the room. */
static int32_t
send(uint32_t command, const void *in, size_t length, size_t room)
{
	static uint8_t seed;
	uint8_t random[CREDENTIAL_RANDOM], *bytes = malloc(length + 1), *answer = malloc(room + 1);
	struct credential_call call = { .command = command, .in = bytes + 1, .in_length = length, .out = answer + 1,
		.out_room = room, .now = now, .owner = owner, .random = random, .crypto = &crypto };
	int32_t result;

	memset(random, ++seed, sizeof(random));
	random[1] = 0x77;
	if (length > 0) {
		memcpy(bytes + 1, in, length);
	}
	memset(answer, 0xee, room + 1);
	result = credential_command(&store, &call);
	got = call.out_length;
	CHECK(got <= room, "%zu bytes answered into %zu", got, room);
	memcpy(out, answer + 1, got < sizeof(out) ? got : sizeof(out));
	free(bytes);
	free(answer);
	return result;
}

static void
create(uint8_t id[CREDENTIAL_ID])
{
	CHECK(send(CREDENTIAL_CREATE, NULL, 0, 21) == 0 && got == 21, "no context");
	memcpy(id, out, CREDENTIAL_ID);
}

/* id and two words, as many commands have it */
static int32_t
about(uint32_t command, const uint8_t *id, uint32_t a, uint32_t b, size_t room)
{
	uint8_t in[24];

	memcpy(in, id, 16);
	credential_put_word(in + 16, a);
	credential_put_word(in + 20, b);
	return send(command, in, sizeof(in), room);
}

/* a credential added (or another command that takes one); a passcode as the library packs it: purpose, length, bytes */
static int32_t
give(uint32_t command, const uint8_t *id, uint32_t type, uint32_t purpose, const char *text)
{
	uint8_t in[16 + 32 + 200 + 4] = { 0 }, data[8 + 160];
	size_t length = type == CREDENTIAL_TYPE_PASSPHRASE ? 8 + strlen(text) : 0;

	credential_put_word(data, purpose);
	credential_put_word(data + 4, (uint32_t)strlen(text));
	memcpy(data + 8, text, strlen(text));

	memcpy(in, id, 16);
	credential_put_word(in + 16, type);
	credential_put_word(in + 16 + 28, (uint32_t)length);
	memcpy(in + 48, data, length);
	credential_put_word(in + 48 + length, 1);
	return send(command, in, 48 + length + 4, 0);
}

static int32_t
add(const uint8_t *id, uint32_t type, const char *text)
{
	return give(CREDENTIAL_ADD, id, type, 0, text);
}

/* met or not, with a requirement iOS can read */
static bool
answered(void)
{
	uint32_t kind = credential_word(out + 4), more = kind == 3 ? 221 : 4;

	CHECK((kind == 1 || kind == 3) && credential_word(out + 16) == more && got == 20 + more &&
	    credential_word(out + 8) == (credential_word(out) ? 2u : 0u), "a requirement iOS cannot read");
	return credential_word(out) != 0;
}

static bool
met(const uint8_t *id, const char *policy)
{
	uint8_t in[16 + 128 + 9] = { 0 };

	memcpy(in, id, 16);
	strcpy((char *)in + 16, policy);
	CHECK(send(CREDENTIAL_VERIFY, in, 16 + strlen(policy) + 1 + 9, 4096) == 0, "no answer to a policy");
	return answered();
}

/* a key's condition, as coreauthd asks for it: true, or { name: value } */
static int32_t
condition(const uint8_t *id, const void *der, size_t length, size_t room)
{
	uint8_t in[16 + 4 + 200 + 4 + 2 + 9] = { 0 };

	memcpy(in, id, 16);
	credential_put_word(in + 16, (uint32_t)length);
	memcpy(in + 20, der, length);
	credential_put_word(in + 20 + length, 2);
	memcpy(in + 24 + length, "od", 2);
	return send(CREDENTIAL_CONDITION, in, 16 + 4 + length + 4 + 2 + 9, room);
}

/* The conditions apps put on what they keep in the keychain. */
static void
conditions(void)
{
	static const uint8_t yes[] = { 1, 1, 0xff }, no[] = { 1, 1, 0 };
	static const uint8_t owner_[] = "\x31\x22\x30\x20\x0c\x03" "cpo" "\x0c\x19" "DeviceOwnerAuthentication";
	static const uint8_t code[] = "\x31\x0a\x30\x08\x0c\x03" "cup" "\x01\x01\xff";
	static const uint8_t finger[] = "\x31\x0a\x30\x08\x0c\x04" "cbio" "\x31\x00";
	static const uint8_t both[] = "\x31\x14\x30\x08\x0c\x04" "cbio" "\x31\x00" "\x30\x08\x0c\x03" "cup" "\x01\x01\xff";
	/* one of, or both of, a finger and the passcode */
	uint8_t some[] = "\x31\x2a\x30\x28\x0c\x04" "ckon" "\x31\x20" "\x30\x08\x0c\x04" "cbio" "\x31\x00"
	    "\x30\x08\x0c\x03" "cup" "\x01\x01\xff" "\x30\x0a\x0c\x05" "pkofn" "\x02\x01\x01";
	static const uint8_t strange[] = "\x31\x0a\x30\x08\x0c\x03" "cxx" "\x01\x01\xff";
	uint8_t id[16], other[16], lie[sizeof(owner_)];

#define ASK(id_, bytes) (condition(id_, bytes, sizeof(bytes) - 1, 4096) == 0 && answered())
	create(id);
	create(other);
	CHECK(condition(id, yes, sizeof(yes), 4096) == 0 && answered(), "always, and not now");
	CHECK(condition(id, no, sizeof(no), 4096) < 0, "never, and answered");
	CHECK(!ASK(id, owner_) && credential_word(out + 4) == 1 && !ASK(id, code) && !ASK(id, some), "met with nothing");
	CHECK(add(id, 2, "123456") == 0 && !ASK(id, owner_), "met by any passcode");
	CHECK(credential_passcode_was_right(&store, id, now), "found right");
	CHECK(ASK(id, owner_) && ASK(id, code) && ASK(id, some), "not met by the right one");
	CHECK(!ASK(other, owner_) && !ASK(other, code), "met in another context");
	CHECK(!ASK(id, finger) && credential_word(out + 4) == 3 && !ASK(id, both), "a passcode for a finger");
	some[sizeof(some) - 2] = 2;
	CHECK(!ASK(id, some) && credential_word(out + 4) == 3, "one of two is not both");
	some[sizeof(some) - 2] = 0;
	CHECK(condition(id, some, sizeof(some) - 1, 4096) < 0, "none of two asked for");
	CHECK(condition(id, strange, sizeof(strange) - 1, 4096) < 0, "a condition nobody knows is answered");
	CHECK(condition(id, owner_, sizeof(owner_) - 1, 23) < 0 && condition(id, finger, sizeof(finger) - 1, 240) < 0, "no room");
	for (size_t cut = 0; cut < sizeof(owner_) - 1; cut++) {
		CHECK(condition(id, owner_, cut, 4096) < 0, "cut to %zu", cut);
	}
	for (size_t at = 0; at < sizeof(owner_) - 1; at++) {
		memcpy(lie, owner_, sizeof(owner_));
		lie[at] ^= 0x81;
		(void)condition(id, lie, sizeof(owner_) - 1, 4096);     /* (nothing read beyond its end) */
	}
	now += CREDENTIAL_GOOD_FOR + 1;
	CHECK(!ASK(id, owner_), "met for ever");
#undef ASK
}

/* The lengths the library insists on, to the byte. */
static void
lengths(void)
{
	uint8_t id[16], nobody[16] = { 9 };

	create(id);
	CHECK(credential_word(out + 17) == 1, "number %u", credential_word(out + 17));
	CHECK(send(CREDENTIAL_CREATE_KEPT, NULL, 0, 21) == 0 && got == 21, "with flags: %zu", got);
	CHECK(send(CREDENTIAL_CREATE_OLD, NULL, 0, 17) == 0 && got == 17, "old: %zu", got);
	CHECK(send(CREDENTIAL_CREATE, NULL, 0, 20) == CREDENTIAL_UNSUPPORTED && got == 0, "into too little room");
	CHECK(send(CREDENTIAL_OPEN, id, 16, 9) == 0 && got == 9 && credential_word(out) == 1 && credential_word(out + 5) == 1, "opened");
	CHECK(send(CREDENTIAL_OPEN_OLD, id, 16, 5) == 0 && got == 5 && credential_word(out) == 1, "opened, old");
	CHECK(send(CREDENTIAL_OPEN, nobody, 16, 9) == 0 && got == 9 && credential_word(out) == 0, "a context nobody made is there");
	CHECK(send(CREDENTIAL_SHARE, id, 16, 0) == 0 && send(CREDENTIAL_SHARE, nobody, 16, 0) == CREDENTIAL_NOT_FOUND, "shared");
	CHECK(send(CREDENTIAL_DELETE, id, 16, 0) == 0, "deleted");
	CHECK(send(CREDENTIAL_OPEN, id, 16, 9) == 0 && credential_word(out) == 0, "deleted and still there");
	for (uint32_t command = 0; command < 256; command++) {
		uint8_t bytes[60];

		memset(bytes, 0xff, sizeof(bytes));
		for (size_t length = 0; length <= sizeof(bytes); length++) {
			(void)send(command, bytes, length, 0);
			(void)send(command, bytes, length, 3);
			(void)send(command, bytes, length, 40);
		}
	}
}

/* Met by the passcode found right in this context, for a time; by nothing a program can say. */
static void
policy(void)
{
	static const char plain[] = "DeviceOwnerAuthentication";
	uint8_t id[16], other[16], zero[16] = { 0 }, secret[CREDENTIAL_SECRET_MOST];

	create(id);
	create(other);
	CHECK(!met(id, plain) && !met(zero, plain), "met with nothing");
	CHECK(add(id, 1, "") < 0 && add(id, 3, "") < 0 && add(id, 10, "") < 0 && add(id, 0, "") < 0 && add(id, 24, "") < 0 &&
	    add(id, 33, "") < 0, "a program's word that somebody was recognised");
	CHECK(add(id, 4, "") == 0 && !met(id, plain), "met by consent alone");
	CHECK(add(id, 2, "123456") == 0 && !met(id, plain), "met by any passcode");
	CHECK(about(CREDENTIAL_CONTAINS, id, 2, 0, 4) == 0 && credential_word(out) == 1, "the typed one is not there");
	CHECK(about(CREDENTIAL_CONTAINS, id, 1, 0, 4) == 0 && credential_word(out) == 0, "found right before it was checked");
	CHECK(credential_secret(&store, id, false, secret, now) == 6 && memcmp(secret, "123456", 6) == 0, "not what was typed");
	CHECK(credential_secret(&store, other, false, secret, now) == 0 && credential_secret(&store, zero, false, secret, now) == 0, "from another");
	CHECK(credential_passcode_was_right(&store, id, now) && !credential_passcode_was_right(&store, zero, now), "found right");
	CHECK(met(id, plain) && !met(other, plain) && !met(zero, plain), "not met, or in the wrong one");
	CHECK(met(id, "DeviceOwnerAuthenticationWithBiometricsOrPasscode"), "or a passcode");
	CHECK(met(id, "BiometricRatchetAuthentication") && !met(other, "BiometricRatchetAuthentication"), "Settings', to change one");
	CHECK(!met(id, "DeviceOwnerAuthenticationWithBiometrics") && !met(id, "TouchIDOnly") && !met(id, "OwnerWithWatch") &&
	    !met(id, "FaceID") && !met(id, ""), "a passcode for a finger");
	CHECK(!met(id, "DeviceOwnerAuthenticationWithBiometrics") && credential_word(out + 4) == 3, "iOS is not told that it wants a finger");
	CHECK(about(CREDENTIAL_CONTAINS, id, 1, 0, 4) == 0 && credential_word(out) == 1, "found right, and not there");
	now += CREDENTIAL_GOOD_FOR;
	CHECK(met(id, plain), "over too soon");
	now++;
	CHECK(!met(id, plain) && credential_secret(&store, id, false, secret, now) == 0, "never over");
	/* typed again, it has to be checked again; taken away, it is gone */
	credential_passcode_was_right(&store, id, now);
	CHECK(met(id, plain) && add(id, 2, "1") == 0 && !met(id, plain), "still right with another one typed");
	credential_passcode_was_right(&store, id, now);
	CHECK(about(CREDENTIAL_REMOVE_TYPE, id, 2, 0, 0) == 0 && !met(id, plain) && credential_secret(&store, id, false, secret, now) == 0,
	    "taken away and there");
	/* a policy's name with no end is none */
	credential_passcode_was_right(&store, id, now);
	{
		uint8_t in[24];

		memcpy(in, id, 16);
		memcpy(in + 16, "DeviceOw", 8);
		CHECK(send(CREDENTIAL_VERIFY, in, 24, 24) == 0 && credential_word(out) == 0, "a name with no end");
	}
}

/* The one there is and the new one beside each other in one context, told apart by what they were typed for. */
static void
purposes(void)
{
	static const char plain[] = "DeviceOwnerAuthentication";
	uint8_t id[16], secret[CREDENTIAL_SECRET_MOST], in[16 + 32 + 8 + 4] = { 0 };
	char longest[CREDENTIAL_SECRET_MOST + 2];

	create(id);
	CHECK(give(CREDENTIAL_ADD, id, 2, 1, "654321") == 0, "a new one");
	CHECK(credential_secret(&store, id, false, secret, now) == 6 && memcmp(secret, "654321", 6) == 0, "the only one");
	CHECK(add(id, 2, "1234") == 0, "the one there is");
	CHECK(credential_secret(&store, id, false, secret, now) == 4 && memcmp(secret, "1234", 4) == 0, "not the one there is");
	CHECK(credential_secret(&store, id, true, secret, now) == 6 && memcmp(secret, "654321", 6) == 0, "not the new one");
	credential_passcode_was_right(&store, id, now);
	CHECK(give(CREDENTIAL_REPLACE, id, 2, 1, "777777") == 0 && met(id, plain), "a new one typed again");
	CHECK(credential_secret(&store, id, true, secret, now) == 6 && memcmp(secret, "777777", 6) == 0, "not replaced");
	CHECK(give(CREDENTIAL_REPLACE, id, 4, 0, "") == CREDENTIAL_UNSUPPORTED, "something else in a passcode's place");
	CHECK(about(CREDENTIAL_CONTAINS_PURPOSE, id, 1, 0, 4) == 0 && credential_word(out) == 1, "not there");
	CHECK(about(CREDENTIAL_CONTAINS_PURPOSE, id, 5, 0, 4) == 0 && credential_word(out) == 0, "there");
	CHECK(about(CREDENTIAL_REMOVE_PURPOSE, id, 1, 0, 0) == 0 && credential_secret(&store, id, true, secret, now) == 0, "not removed");
	CHECK(about(CREDENTIAL_CONTAINS, id, 2, 0, 4) == 0 && credential_word(out) == 1, "the other one went along");
	CHECK(about(CREDENTIAL_REMOVE_PURPOSE, id, 0, 0, 0) == 0 && about(CREDENTIAL_CONTAINS, id, 2, 0, 4) == 0 &&
	    credential_word(out) == 0, "none left and one there");
	CHECK(give(CREDENTIAL_ADD, id, 2, 1, "a") == 0 && give(CREDENTIAL_ADD, id, 2, 2, "b") == 0 &&
	    give(CREDENTIAL_ADD, id, 2, 3, "c") == 0 && give(CREDENTIAL_ADD, id, 2, 4, "d") == CREDENTIAL_NO_ROOM, "more than there is room");
	/* lengths that lie */
	memset(longest, 'x', sizeof(longest));
	longest[CREDENTIAL_SECRET_MOST + 1] = 0;
	CHECK(give(CREDENTIAL_ADD, id, 2, 1, longest) == CREDENTIAL_UNSUPPORTED, "too long");
	longest[CREDENTIAL_SECRET_MOST] = 0;
	CHECK(give(CREDENTIAL_ADD, id, 2, 1, longest) == 0, "the longest");
	memcpy(in, id, 16);
	credential_put_word(in + 16, 2);
	credential_put_word(in + 16 + 28, 8);
	for (uint32_t bytes = 1; bytes != 0; bytes <<= 1) {
		credential_put_word(in + 16 + 36, bytes);
		CHECK(send(CREDENTIAL_ADD, in, sizeof(in), 0) == CREDENTIAL_UNSUPPORTED, "%u bytes out of nothing", bytes);
	}
	credential_put_word(in + 16 + 28, 4);
	CHECK(send(CREDENTIAL_ADD, in, sizeof(in), 0) == CREDENTIAL_UNSUPPORTED, "no length at all");
}

/* Data kept with a context, its own only. */
static void
data(void)
{
	uint8_t id[16], other[16], in[16 + 8 + 300 + 4] = { 0 }, ask[25] = { 0 }, secret[CREDENTIAL_SECRET_MOST];

	/* the two kinds that are a passcode: the key store has it from there, the secure one nobody else */
	for (uint32_t type = CREDENTIAL_DATA_SECURE; type <= CREDENTIAL_DATA_EXTRACTABLE; type += 2) {
		create(id);
		memcpy(in, id, 16);
		credential_put_word(in + 16, type);
		credential_put_word(in + 20, 6);
		memcpy(in + 24, "246802", 6);
		CHECK(!credential_says_none(&store, id), "none before anything was said");
		CHECK(send(CREDENTIAL_SET_DATA, in, 32, 0) == 0, "not taken");
		CHECK(credential_secret(&store, id, false, secret, now) == 6 && memcmp(secret, "246802", 6) == 0 &&
		    credential_secret(&store, id, true, secret, now) == 6, "not a passcode");
		memcpy(ask, id, 16);
		credential_put_word(ask + 16, type);
		CHECK((send(CREDENTIAL_GET_DATA, ask, 25, 100) == 0) == (type == CREDENTIAL_DATA_EXTRACTABLE), "read back");
		add(id, 2, "1357");
		CHECK(credential_secret(&store, id, false, secret, now) == 4 && credential_secret(&store, id, true, secret, now) == 0,
		    "the typed one goes first");
		CHECK(about(CREDENTIAL_REMOVE_TYPE, id, 2, 0, 0) == 0, "removed");
		CHECK(credential_secret(&store, id, false, secret, now + CREDENTIAL_GOOD_FOR) == 6 &&
		    credential_secret(&store, id, false, secret, now + CREDENTIAL_GOOD_FOR + 1) == 0, "kept for ever");
		CHECK(!credential_says_none(&store, id), "none only because it is old");
		credential_put_word(in + 20, 0);
		CHECK(send(CREDENTIAL_SET_DATA, in, 24, 0) == 0 && credential_says_none(&store, id), "none, said so");
		CHECK(send(CREDENTIAL_DELETE, id, 16, 0) == 0 && !credential_says_none(&store, id), "deleted");
	}
	memset(in, 0, sizeof(in));

	create(id);
	create(other);
	memcpy(in, id, 16);
	credential_put_word(in + 16, 6);
	credential_put_word(in + 20, 4);
	memcpy(in + 24, "data", 4);
	CHECK(send(CREDENTIAL_SET_DATA, in, 32, 0) == 0, "not taken");
	memcpy(ask, id, 16);
	credential_put_word(ask + 16, 6);
	CHECK(send(CREDENTIAL_GET_DATA, ask, 25, 100) == 0 && got == 4 && memcmp(out, "data", 4) == 0, "not given back");
	CHECK(send(CREDENTIAL_GET_DATA, ask, 25, 3) == CREDENTIAL_NO_ROOM && got == 0, "into too little room");
	ask[20] = 1;
	CHECK(send(CREDENTIAL_GET_DATA, ask, 25, 4) == 0 && got == 4 && credential_word(out) == 4, "its size");
	ask[20] = 0;
	memcpy(ask, other, 16);
	CHECK(send(CREDENTIAL_GET_DATA, ask, 25, 100) == CREDENTIAL_NOT_FOUND, "another context's");
	credential_put_word(in + 20, 5);
	CHECK(send(CREDENTIAL_SET_DATA, in, 28, 0) == CREDENTIAL_UNSUPPORTED, "longer than its bytes");
	credential_put_word(in + 20, 0xfffffff0u);
	CHECK(send(CREDENTIAL_SET_DATA, in, sizeof(in), 0) == CREDENTIAL_UNSUPPORTED, "a length that wraps");
	credential_put_word(in + 20, 300);
	CHECK(send(CREDENTIAL_SET_DATA, in, sizeof(in), 0) == CREDENTIAL_NO_ROOM, "more than is kept");
	credential_put_word(in + 20, 0);
	memcpy(ask, id, 16);
	CHECK(send(CREDENTIAL_SET_DATA, in, 28, 0) == 0 && send(CREDENTIAL_GET_DATA, ask, 25, 100) == CREDENTIAL_NOT_FOUND, "not forgotten");
	credential_put_word(in + 20, 1);
	for (uint32_t type = 100; type < 100 + CREDENTIAL_DATA; type++) {
		credential_put_word(in + 16, type);
		CHECK(send(CREDENTIAL_SET_DATA, in, 32, 0) == 0, "piece %u", type);
	}
	credential_put_word(in + 16, 1000);
	CHECK(send(CREDENTIAL_SET_DATA, in, 32, 0) == CREDENTIAL_NO_ROOM, "one too many");
	CHECK(send(CREDENTIAL_DELETE, id, 16, 0) == 0, "deleted");
	memcpy(in, other, 16);
	CHECK(send(CREDENTIAL_SET_DATA, in, 32, 0) == 0, "a deleted context's data still takes the room");
}

/* The seal against what others made of it: Apple's own library (macOS 27.3, as MinimalAppleACM's tests have it) and
 * Python's cryptography; and nothing taken that is not whole. */
static void
seal(void)
{
	static const uint8_t apple_id[16] = { 'U', 'K', 'E', 'A', 'C', 'M', 1, 0, 20 };
	static const uint8_t apple_seed[32] = {
		0x8f, 0x4e, 0x2c, 0x13, 0x6f, 0xda, 0x80, 0xa1, 0x12, 0xcd, 0x73, 0xab, 0x49, 0x8e, 0x42, 0x99,
		0x9f, 0x39, 0x8b, 0x7c, 0x06, 0x79, 0x1f, 0x9d, 0xc7, 0xa7, 0x31, 0x43, 0x28, 0xb3, 0xe0, 0xe8 };
	static const uint8_t apple[39] = {
		0x02, 0xa8, 0x2a, 0xd7, 0xf4, 0x03, 0xff, 0xb0, 0x13, 0xe5, 0x93, 0x5d, 0xa9, 0x3e, 0xfd, 0xbc, 0x9e,
		0x9b, 0xad, 0xf5, 0x0d, 0x7c, 0x5a,
		0x5a, 0x85, 0xbd, 0x63, 0xaf, 0xc5, 0xe4, 0x10, 0x9f, 0xa8, 0xf0, 0x4f, 0x40, 0x7c, 0x4e, 0x8a };
	static const char text[] = "a longer passcode, 37 bytes of it all";
	static const uint8_t python[37 + 16] = {
		0x70, 0xba, 0x4b, 0x39, 0x85, 0x25, 0x06, 0xdd, 0x3b, 0x4b, 0x7f, 0xbe, 0x04, 0x46, 0x7c, 0x3c, 0x87,
		0x0f, 0x34, 0xe3, 0x8f, 0x51, 0xb9, 0xdc, 0xd1, 0xdf, 0xf7, 0x9a, 0x91, 0x8b, 0x2f, 0xd2, 0x55, 0xac, 0x29,
		0x36, 0x83, 0x2e, 0x26, 0x90, 0xa0, 0x3b, 0x86, 0x2e, 0x4c, 0xf1, 0x89, 0x8e, 0xb7, 0x6d, 0xdb, 0x59,
		0xc8 };
	uint8_t id[16], seed[32], nonce[16], plain[64], blob[128], changed[39];

	CHECK(credential_unseal(&crypto, apple_id, apple_seed, apple, 39, plain) && memcmp(plain, "ABCDEF", 6) == 0, "Apple's");
	for (size_t bit = 0; bit < 39 * 8; bit++) {
		memcpy(changed, apple, 39);
		changed[bit / 8] ^= (uint8_t)(1 << (bit % 8));
		memset(plain, 0, sizeof(plain));
		CHECK(!credential_unseal(&crypto, apple_id, apple_seed, changed, 39, plain) && plain[0] == 0, "bit %zu", bit);
	}
	for (size_t length = 0; length < 39; length++) {
		CHECK(!credential_unseal(&crypto, apple_id, apple_seed, apple, length, plain), "cut to %zu", length);
	}
	for (int i = 0; i < 32; i++) {
		id[i % 16] = (uint8_t)(i % 16);
		nonce[i % 16] = (uint8_t)(200 + i % 16);
		seed[i] = (uint8_t)(100 + i);
	}
	credential_seal(&crypto, id, seed, nonce, (const uint8_t *)text, 37, blob);
	CHECK(blob[0] == 2 && memcmp(blob + 1, nonce, 16) == 0 && memcmp(blob + 17, python, sizeof(python)) == 0, "Python's");
	CHECK(credential_unseal(&crypto, id, seed, blob, 37 + 33, plain) && memcmp(plain, text, 37) == 0, "and back");
}

/* A passcode as Settings gives it to coreauthd: the seed asked for, the passcode sealed with it, read back sealed. */
static void
sealed(void)
{
	uint8_t id[16], other[16], in[16 + 8 + 300 + 13] = { 0 }, ask[16 + 5 + 13] = { 0 }, seed[32], nonce[16] = { 5 };
	uint8_t secret[CREDENTIAL_SECRET_MOST], plain[64];
	static const uint8_t as_sealed[13] = { 1, 0, 0, 0, CREDENTIAL_PARAMETER_FORM, 0, 0, 0, 1, 0, 0, 0, CREDENTIAL_FORM_SEALED };

	create(id);
	create(other);
	memcpy(ask, id, 16);
	credential_put_word(ask + 16, CREDENTIAL_DATA_SEED);
	ask[20] = 1;
	CHECK(send(CREDENTIAL_GET_DATA, ask, 25, 4) == 0 && got == 4 && credential_word(out) == 32, "the seed's size");
	ask[20] = 0;
	CHECK(send(CREDENTIAL_GET_DATA, ask, 25, 32) == 0 && got == 32, "a seed");
	memcpy(seed, out, 32);
	CHECK(send(CREDENTIAL_GET_DATA, ask, 25, 128) == 0 && got == 32 && memcmp(out, seed, 32) == 0, "another the second time");
	memcpy(ask, other, 16);
	CHECK(send(CREDENTIAL_GET_DATA, ask, 25, 32) == 0 && memcmp(out, seed, 32) != 0, "the same for another context");
	memcpy(in, id, 16);
	credential_put_word(in + 16, CREDENTIAL_DATA_SEED);
	credential_put_word(in + 20, 32);
	CHECK(send(CREDENTIAL_SET_DATA, in, 16 + 8 + 32 + 4, 0) == CREDENTIAL_UNSUPPORTED, "a seed of a program's own choice");

	credential_put_word(in + 16, CREDENTIAL_DATA_EXTRACTABLE);
	credential_put_word(in + 20, 39);
	credential_seal(&crypto, id, seed, nonce, (const uint8_t *)"192837", 6, in + 24);
	memcpy(in + 24 + 39, as_sealed, 13);
	CHECK(send(CREDENTIAL_SET_DATA, in, 24 + 39 + 13, 0) == 0, "not taken");
	CHECK(credential_secret(&store, id, false, secret, now) == 6 && memcmp(secret, "192837", 6) == 0, "not the passcode");
	/* another's, or a damaged one: refused, and what was there stays */
	memcpy(in, other, 16);
	CHECK(send(CREDENTIAL_SET_DATA, in, 24 + 39 + 13, 0) == CREDENTIAL_UNSUPPORTED &&
	    credential_secret(&store, other, true, secret, now) == 0, "taken in another context");
	memcpy(in, id, 16);
	in[24 + 20] ^= 1;
	CHECK(send(CREDENTIAL_SET_DATA, in, 24 + 39 + 13, 0) == CREDENTIAL_UNSUPPORTED &&
	    credential_secret(&store, id, false, secret, now) == 6, "a damaged one taken");

	memcpy(ask, id, 16);
	credential_put_word(ask + 16, CREDENTIAL_DATA_EXTRACTABLE);
	memcpy(ask + 21, as_sealed, 13);
	ask[20] = 1;
	CHECK(send(CREDENTIAL_GET_DATA, ask, sizeof(ask), 4) == 0 && credential_word(out) == 39, "its size, sealed");
	ask[20] = 0;
	CHECK(send(CREDENTIAL_GET_DATA, ask, sizeof(ask), 38) == CREDENTIAL_NO_ROOM && got == 0, "into too little room");
	CHECK(send(CREDENTIAL_GET_DATA, ask, sizeof(ask), 39) == 0 && got == 39 &&
	    credential_unseal(&crypto, id, seed, out, 39, plain) && memcmp(plain, "192837", 6) == 0, "not to be opened");
	CHECK(send(CREDENTIAL_GET_DATA, ask, 25, 39) == 0 && got == 6 && memcmp(out, "192837", 6) == 0, "as it is");
	/* its age, as coreauthd works it out */
	now += 1234;
	credential_put_word(ask + 16, CREDENTIAL_DATA_EXTRACTABLE | CREDENTIAL_PROPERTY_AT << 16);
	CHECK(send(CREDENTIAL_GET_DATA, ask, 25, 8) == 0 && got == 8 && credential_word(out) == now - 1234, "when");
	credential_put_word(ask, CREDENTIAL_VARIABLE_NOW);
	CHECK(send(CREDENTIAL_GET_VARIABLE, ask, 4, 128) == 0 && got == 8 && credential_word(out) == now, "now");
	/* parameters that lie about their lengths */
	CHECK(!credential_says_sealed(as_sealed, 12) && !credential_says_sealed(as_sealed, 3) && credential_says_sealed(as_sealed, 13),
	    "cut parameters");
}

/* How many contexts there are and may be, of both kinds: with no answer coreauthd drops one for each it makes. */
static void
pools(void)
{
	uint8_t which[4], id[16];

	create(id);
	create(id);
	CHECK(send(CREDENTIAL_CREATE_KEPT, NULL, 0, 21) == 0, "one to keep");
	credential_put_word(which, CREDENTIAL_VARIABLE_POOLS);
	CHECK(send(CREDENTIAL_GET_VARIABLE, which, 4, 128) == 0 && got == 26, "%zu bytes", got);
	CHECK(credential_word(out) == (CREDENTIAL_CONTEXTS | CREDENTIAL_DISPOSABLE << 16) && credential_word(out + 4) == (3 | 1 << 16) &&
	    credential_word(out + 8) == 2, "%x %x %x", credential_word(out), credential_word(out + 4), credential_word(out + 8));
	CHECK(send(CREDENTIAL_GET_VARIABLE, which, 4, 25) == CREDENTIAL_UNSUPPORTED, "into too little room");
	credential_put_word(which, 36);
	CHECK(send(CREDENTIAL_GET_VARIABLE, which, 4, 128) == CREDENTIAL_NOT_FOUND && got == 0, "one nobody set");
	CHECK(send(0x2c, which, 4, 0) == CREDENTIAL_UNSUPPORTED, "set, and gone after a restart");
}

/* The ratchet's state as coreauthd asks for it: there is none; what would start one is refused. */
static void
ratchet(void)
{
	uint8_t in[16 + 4 + 4 + 12] = { 0 };

	credential_put_word(in + 20, 12);
	credential_put_word(in + 24, CREDENTIAL_RATCHET);
	credential_put_word(in + 28, CREDENTIAL_RATCHET_STATE);
	CHECK(send(CREDENTIAL_CONTROL, in, sizeof(in), 1024) == 0 && got == 4 + 512 && credential_word(out) == 512, "%zu bytes", got);
	CHECK(send(CREDENTIAL_CONTROL, in, sizeof(in), 515) == CREDENTIAL_UNSUPPORTED && got == 0, "into too little room");
	credential_put_word(in + 28, CREDENTIAL_RATCHET_RESET);
	CHECK(send(CREDENTIAL_CONTROL, in, sizeof(in), 1024) == 0 && got == 0, "nothing to reset");
	credential_put_word(in + 28, 0);
	CHECK(send(CREDENTIAL_CONTROL, in, sizeof(in), 1024) == CREDENTIAL_UNSUPPORTED, "said yes to what is not there");
	credential_put_word(in + 24, 2);
	CHECK(send(CREDENTIAL_CONTROL, in, sizeof(in), 1024) == CREDENTIAL_UNSUPPORTED, "somebody else's");
}

/* A program that goes takes its contexts along but not those it handed on; a full table gives up the oldest. */
static void
gone(void)
{
	uint8_t mine[16], handed[16], theirs[16], id[16];

	create(mine);
	create(handed);
	send(CREDENTIAL_SHARE, handed, 16, 0);
	owner = 2;
	create(theirs);
	credential_owner_gone(&store, 1);
	CHECK(credential_find(&store, mine) == NULL && credential_find(&store, handed) != NULL &&
	    credential_find(&store, theirs) != NULL, "the wrong ones gone");
	add(handed, 2, "4321");
	credential_passcode_was_right(&store, handed, now);
	for (int i = 0; i < CREDENTIAL_CONTEXTS - 2; i++) {
		create(id);
	}
	CHECK(store.pushed_out == 0 && credential_find(&store, handed) != NULL, "pushed out with room left");
	create(id);
	CHECK(store.pushed_out == 1 && credential_find(&store, handed) == NULL && credential_find(&store, theirs) != NULL, "not the oldest");
	for (size_t i = 0; i + 4 <= sizeof(store); i++) {
		CHECK(memcmp((uint8_t *)&store + i, "4321", 4) != 0, "a passcode left behind at %zu", i);
	}
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "lengths", lengths }, { "policy", policy }, { "conditions", conditions }, { "purposes", purposes }, { "data", data }, { "gone", gone },
		{ "seal", seal }, { "sealed", sealed }, { "pools", pools }, { "ratchet", ratchet },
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
