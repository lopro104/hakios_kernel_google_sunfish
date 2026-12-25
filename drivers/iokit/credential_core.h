/*
 * What Apple's credential manager (the "ACM" of the Secure Enclave) keeps for LocalAuthentication, apart from the
 * kernel, so that the host tests it (workbench/credential_test.c): contexts, the credentials entered into each, and the
 * answer to "is this policy met in this context". The commands are those LocalAuthenticationCore of iOS 27.3.1 sends
 * (its LibCall_ACM* functions), with the lengths it insists on; what is not known here is refused, and a policy is met
 * by one thing only: the screen's passcode, entered into the context and found right (credential_passcode_was_right).
 *
 * That the service can be stood in for at all, and most of the commands, were first worked out by DenialOfGravity
 * (ios-redfin, SweetACM.cpp, MIT) and by the MinimalAppleACM contributors (TongHuaQWQ, BSD-2-Clause-Patent); this is
 * written anew after them and after the library.
 *
 * Nothing in here locks, allocates or calls out: the driver (MiniCredentialManager.cpp) does.
 */
#ifndef HAKIOS_CREDENTIAL_CORE_H
#define HAKIOS_CREDENTIAL_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "credential_seal.h"
#include "der_core.h"

#define CREDENTIAL_MAGIC        0x53435244u     /* a command's first word */
#define CREDENTIAL_HEADER       8               /* magic, command, two bytes, version */
#define CREDENTIAL_ID           16
#define CREDENTIAL_CONTEXTS     128
#define CREDENTIAL_DATA         64              /* pieces of data kept, of all the contexts */
#define CREDENTIAL_DATA_MOST    256             /* bytes of one */
#define CREDENTIAL_SECRETS      3               /* passcodes typed into one context, each for a purpose of its own */
#define CREDENTIAL_SECRET_MOST  128             /* bytes of one */
#define CREDENTIAL_GOOD_FOR     600000          /* milliseconds a passcode found right counts in its context */
#define CREDENTIAL_DISPOSABLE   96              /* contexts iOS may have of the kind it gives up first */
#define CREDENTIAL_RANDOM       32

/* the library's errors */
enum {
	CREDENTIAL_OK           = 0,
	CREDENTIAL_UNSUPPORTED  = -3,           /* also: bad arguments; it tries an older command after this one */
	CREDENTIAL_NO_ROOM      = -4,
	CREDENTIAL_NOT_FOUND    = -7,
};

enum {
	CREDENTIAL_CREATE_OLD   = 0x01,         /* out 17: id, a byte */
	CREDENTIAL_DELETE       = 0x02,         /* id */
	CREDENTIAL_VERIFY       = 0x03,         /* id, policy's name with its 0, ...; out: met or not, a requirement */
	CREDENTIAL_CONTAINS     = 0x04,         /* id, type, purpose; out: a word */
	CREDENTIAL_ADD          = 0x05,         /* id, credential (32 bytes, the last word its data's length; data), scope;
						 * a passcode's data: its purpose, its length, itself */
	CREDENTIAL_REMOVE_VALUE = 0x06,
	CREDENTIAL_REMOVE_TYPE  = 0x09,         /* id, type, scope */
	CREDENTIAL_CONTAINS_PURPOSE = 0x0d,     /* id, purpose, scope: a passcode typed for that; out: a word */
	CREDENTIAL_REPLACE      = 0x0f,         /* as ADD: a passcode instead of the one typed for the same purpose */
	CREDENTIAL_REMOVE_PURPOSE = 0x10,       /* id, purpose, scope */
	CREDENTIAL_OPEN_OLD     = 0x12,         /* id; out 5: known, a byte */
	CREDENTIAL_SHARE        = 0x13,         /* id: it is about to be handed to another program */
	CREDENTIAL_PROBE        = 0x16,
	CREDENTIAL_GET_VARIABLE = 0x19,         /* which; out: its bytes */
	CREDENTIAL_CONDITION    = 0x20,         /* id, length, a key's condition, length, the operation, ...; out: as VERIFY */
	CREDENTIAL_CREATE       = 0x24,         /* out 21: id, a byte, a number for the logs */
	CREDENTIAL_OPEN         = 0x25,         /* id; out 9: known, a byte, the number */
	CREDENTIAL_SET_DATA     = 0x28,         /* id, type, length, data, parameters */
	CREDENTIAL_GET_DATA     = 0x29,         /* id, type (with a property above it), only its size?, parameters */
	CREDENTIAL_CONTROL      = 0x33,         /* no id, parameters, length, words: whose, what, ...; out: length, bytes */
	CREDENTIAL_CREATE_KEPT  = 0x34,         /* as CREATE, a context iOS does not count as disposable */
};

/* how much more there is to a requirement of a kind (Apple's _Util_AllocRequirement) */
#define CREDENTIAL_REQUIREMENT_PASSCODE 4
#define CREDENTIAL_REQUIREMENT_BIOMETRY 221

/* the variables known (coreauthd asks for them) */
enum {
	CREDENTIAL_VARIABLE_POOLS = 69,         /* 26 bytes, half words: how many contexts there can be, how many disposable
						 * ones; how many there are; the kept ones; the disposable ones */
	CREDENTIAL_VARIABLE_NOW   = 71,         /* 8 bytes: milliseconds, as CREDENTIAL_PROPERTY_AT */
};

#define CREDENTIAL_PROPERTY_AT  1               /* of a piece of data (its number above the type's): when it came, 8 bytes */
#define CREDENTIAL_PARAMETER_FORM 14            /* of SET_DATA and GET_DATA, a byte: how the data travels ... */
#define CREDENTIAL_FORM_SEALED  2               /* ... as credential_seal.h has it */

enum {
	CREDENTIAL_TYPE_PASSCODE_RIGHT  = 1,    /* only ever put there from here */
	CREDENTIAL_TYPE_PASSPHRASE      = 2,    /* what somebody typed */
	CREDENTIAL_TYPE_BIOMETRY        = 3,
	CREDENTIAL_TYPE_PASSCODE_RIGHT2 = 10,
	CREDENTIAL_TYPES                = 24,
};

/* CREDENTIAL_CONTROL to the "ratchet", the hour's wait of Stolen Device Protection */
enum {
	CREDENTIAL_RATCHET        = 1,          /* the first word */
	CREDENTIAL_RATCHET_RESET  = 1,          /* the second */
	CREDENTIAL_RATCHET_STATE  = 2,
	CREDENTIAL_RATCHET_LENGTH = 512,        /* the state: seven durations in milliseconds; at 256 a word, 0: not started */
};

/* The data known: two are a passcode somebody typed too, kept as long as one (the first only keybagd and its like may read
 * back). They are kept here as they are, however they came. */
enum {
	CREDENTIAL_DATA_SECURE          = 5,
	CREDENTIAL_DATA_EXTRACTABLE     = 7,    /* ManagedConfiguration's, when Settings changes the passcode */
	CREDENTIAL_DATA_SEED            = 13,   /* made here when first asked for: seals the two above (credential_seal.h) */
	CREDENTIAL_DATA_SEED2           = 14,   /* made the same way; what for is not known */
};

/* a passcode as somebody typed it, for CREDENTIAL_GOOD_FOR at most; purpose 0 is the one there is, others a new one */
struct credential_typed {
	bool used;
	uint32_t purpose;
	uint64_t at;                            /* when */
	uint16_t length;
	uint8_t bytes[CREDENTIAL_SECRET_MOST];
};

struct credential_context {
	bool used;
	bool kept;                              /* not one of the disposable ones */
	bool shared;                            /* another program may have it: outlives the one that made it */
	uint8_t id[CREDENTIAL_ID];
	uint32_t number;
	uint64_t age;                           /* the smallest is the oldest */
	uint64_t owner;
	uint32_t has;                           /* the credentials in it, a bit a type */
	bool right;                             /* the passcode was found right for it ... */
	uint64_t right_at;                      /* ... then */
	bool none;                              /* what was typed is that there is to be none */
	struct credential_typed typed[CREDENTIAL_SECRETS];
};

struct credential_data {
	bool used;
	uint8_t context;
	uint32_t type;
	uint64_t at;                            /* when */
	uint16_t length;
	uint8_t bytes[CREDENTIAL_DATA_MOST];
};

struct credential_store {
	struct credential_context contexts[CREDENTIAL_CONTEXTS];
	struct credential_data data[CREDENTIAL_DATA];
	uint64_t age;
	uint32_t number;
	uint32_t made, pushed_out, met, not_met;
};

/* one command: what the driver knows beside its bytes */
struct credential_call {
	uint32_t command;
	const uint8_t *in;                      /* after the header */
	size_t in_length;
	uint8_t *out;
	size_t out_room, out_length;
	uint64_t now;                           /* milliseconds, only growing */
	uint64_t owner;                         /* the program's connection */
	bool may_read_secure;                   /* the program may have a passcode back that was typed as a secure one */
	const uint8_t *random;                  /* CREDENTIAL_RANDOM bytes nobody can guess */
	const struct credential_crypto *crypto;
};

static inline uint32_t
credential_word(const uint8_t *bytes)
{
	return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static inline void
credential_put_word(uint8_t *bytes, uint32_t word)
{
	bytes[0] = (uint8_t)word;
	bytes[1] = (uint8_t)(word >> 8);
	bytes[2] = (uint8_t)(word >> 16);
	bytes[3] = (uint8_t)(word >> 24);
}

static inline void
credential_put_long(uint8_t *bytes, uint64_t value)
{
	credential_put_word(bytes, (uint32_t)value);
	credential_put_word(bytes + 4, (uint32_t)(value >> 32));
}

static inline struct credential_context *
credential_find(struct credential_store *store, const uint8_t *id)
{
	for (size_t i = 0; i < CREDENTIAL_CONTEXTS; i++) {
		if (store->contexts[i].used && memcmp(store->contexts[i].id, id, CREDENTIAL_ID) == 0) {
			return &store->contexts[i];
		}
	}
	return NULL;
}

static inline void
credential_drop(struct credential_store *store, struct credential_context *context)
{
	uint8_t index = (uint8_t)(context - store->contexts);

	for (size_t i = 0; i < CREDENTIAL_DATA; i++) {
		if (store->data[i].used && store->data[i].context == index) {
			credential_wipe(&store->data[i], sizeof(store->data[i]));
		}
	}
	credential_wipe(context, sizeof(*context));
}

/* A program is gone, and with it the contexts nobody else was given. */
static inline void
credential_owner_gone(struct credential_store *store, uint64_t owner)
{
	for (size_t i = 0; i < CREDENTIAL_CONTEXTS; i++) {
		if (store->contexts[i].used && store->contexts[i].owner == owner && !store->contexts[i].shared) {
			credential_drop(store, &store->contexts[i]);
		}
	}
}

static inline struct credential_typed *
credential_typed_for(struct credential_context *context, uint32_t purpose)
{
	for (size_t i = 0; i < CREDENTIAL_SECRETS; i++) {
		if (context->typed[i].used && context->typed[i].purpose == purpose) {
			return &context->typed[i];
		}
	}
	return NULL;
}

/* A passcode typed is forgotten, and with the last one that there was any. */
static inline void
credential_untype(struct credential_context *context, struct credential_typed *typed)
{
	credential_wipe(typed, sizeof(*typed));
	context->has &= ~(1u << CREDENTIAL_TYPE_PASSPHRASE);
	for (size_t i = 0; i < CREDENTIAL_SECRETS; i++) {
		if (context->typed[i].used) {
			context->has |= 1u << CREDENTIAL_TYPE_PASSPHRASE;
		}
	}
}

static inline void
credential_take_away(struct credential_context *context, uint32_t type)
{
	context->has &= ~(1u << type);
	if (type == CREDENTIAL_TYPE_PASSPHRASE) {
		credential_wipe(context->typed, sizeof(context->typed));
	}
	if (type == CREDENTIAL_TYPE_PASSCODE_RIGHT || type == CREDENTIAL_TYPE_PASSPHRASE) {
		context->has &= ~(1u << CREDENTIAL_TYPE_PASSCODE_RIGHT);
		context->right = false;
	}
}

/* What was typed or found right too long ago counts for nothing, and is not kept. */
static inline void
credential_age(struct credential_context *context, uint64_t now)
{
	for (size_t i = 0; i < CREDENTIAL_SECRETS; i++) {
		if (context->typed[i].used && now - context->typed[i].at > CREDENTIAL_GOOD_FOR) {
			credential_untype(context, &context->typed[i]);
		}
	}
	if (context->right && now - context->right_at > CREDENTIAL_GOOD_FOR) {
		context->has &= ~(1u << CREDENTIAL_TYPE_PASSCODE_RIGHT);
		context->right = false;
	}
}

static inline bool
credential_data_is_passcode(uint32_t type)
{
	return type == CREDENTIAL_DATA_SECURE || type == CREDENTIAL_DATA_EXTRACTABLE;
}

/* The same for the passcodes among the data. */
static inline void
credential_age_data(struct credential_store *store, uint64_t now)
{
	for (size_t i = 0; i < CREDENTIAL_DATA; i++) {
		if (store->data[i].used && credential_data_is_passcode(store->data[i].type) &&
		    now - store->data[i].at > CREDENTIAL_GOOD_FOR) {
			credential_wipe(&store->data[i], sizeof(store->data[i]));
		}
	}
}

/* The passcode was checked for this context and is right: said by the key store, and by nobody else. */
static inline bool
credential_passcode_was_right(struct credential_store *store, const uint8_t *id, uint64_t now)
{
	struct credential_context *context = credential_find(store, id);

	if (context == NULL) {
		return false;
	}
	context->right = true;
	context->right_at = now;
	context->has |= 1u << CREDENTIAL_TYPE_PASSCODE_RIGHT;
	return true;
}

/*
 * A passcode typed into a context, for the key store: the one there is (is_new false: the one typed for purpose 0, or
 * the only one), or the one that is to be; or, with none typed, the one among its data. Its length, or 0 when there is
 * none.
 */
static inline size_t
credential_secret(struct credential_store *store, const uint8_t *id, bool is_new, uint8_t secret[CREDENTIAL_SECRET_MOST],
    uint64_t now)
{
	struct credential_context *context = credential_find(store, id);
	struct credential_typed *typed = NULL;
	size_t count = 0;

	if (context == NULL) {
		return 0;
	}
	credential_age(context, now);
	for (size_t i = 0; i < CREDENTIAL_SECRETS; i++) {
		if (context->typed[i].used) {
			count++;
			if ((context->typed[i].purpose != 0) == is_new) {
				typed = &context->typed[i];
			}
		}
	}
	for (size_t i = 0; i < CREDENTIAL_SECRETS && typed == NULL && count == 1 && !is_new; i++) {
		if (context->typed[i].used) {
			typed = &context->typed[i];
		}
	}
	if (typed != NULL) {
		memcpy(secret, typed->bytes, typed->length);
		return typed->length;
	}
	credential_age_data(store, now);
	for (size_t i = 0; i < CREDENTIAL_DATA && count == 0; i++) {
		const struct credential_data *data = &store->data[i];

		if (data->used && &store->contexts[data->context] == context && credential_data_is_passcode(data->type) &&
		    data->length <= CREDENTIAL_SECRET_MOST) {
			memcpy(secret, data->bytes, data->length);
			return data->length;
		}
	}
	return 0;
}

/* Whether a context says that there is to be no passcode: not the same as saying nothing, or no longer. */
static inline bool
credential_says_none(struct credential_store *store, const uint8_t *id)
{
	const struct credential_context *context = credential_find(store, id);

	return context != NULL && context->none;
}

/* What it takes to meet something, the harder the higher. */
enum credential_need {
	CREDENTIAL_NEEDS_NOTHING,
	CREDENTIAL_NEEDS_PASSCODE,
	CREDENTIAL_NEEDS_BIOMETRY,              /* or another device: never met here */
	CREDENTIAL_NEEDS_UNKNOWN,               /* not understood: never met, and said so */
};

/*
 * What a policy asks for. A passcode is not enough for those that want a finger, a face or another device alone.
 * "BiometricRatchetAuthentication" is the owner's by any means as long as Stolen Device Protection is off, and it cannot be
 * on (credential_get_variable): Settings asks for it before a passcode is changed.
 */
static inline enum credential_need
credential_policy_needs(const uint8_t *name, size_t length)
{
	static const char *const other[] = { "Biometr", "TouchID", "FaceID", "Watch", "Companion" };
	static const char *const enough[] = { "Passcode", "BiometricRatchet" };
	enum credential_need need = length > 0 ? CREDENTIAL_NEEDS_PASSCODE : CREDENTIAL_NEEDS_UNKNOWN;

	for (size_t at = 0; at < length; at++) {
		for (size_t i = 0; i < sizeof(enough) / sizeof(enough[0]); i++) {
			size_t n = strlen(enough[i]);

			if (length - at >= n && memcmp(name + at, enough[i], n) == 0) {
				return CREDENTIAL_NEEDS_PASSCODE;
			}
		}
		for (size_t i = 0; i < sizeof(other) / sizeof(other[0]); i++) {
			size_t n = strlen(other[i]);

			if (length - at >= n && memcmp(name + at, other[i], n) == 0) {
				need = CREDENTIAL_NEEDS_BIOMETRY;
			}
		}
	}
	return need;
}

static inline enum credential_need credential_condition_needs(struct der condition, bool inner);

/* One of a condition's parts: "cpo" a policy's name, "cup" the passcode, "cbio" a finger or face, "ckon" some of several. */
static inline enum credential_need
credential_part_needs(struct der name, struct der value, bool inner)
{
	struct der inside;
	bool yes;

	if (der_is(name, "cpo") && der_only(value, DER_TEXT, &inside)) {
		return credential_policy_needs(inside.bytes, inside.length);
	}
	if (der_is(name, "cup") && der_bool(value, &yes) && yes) {
		return CREDENTIAL_NEEDS_PASSCODE;
	}
	if (der_is(name, "cbio") || der_is(name, "cwtch")) {
		return CREDENTIAL_NEEDS_BIOMETRY;
	}
	if (der_is(name, "ckon") && !inner) {
		struct der from, key, at, many;
		bool broken = false;
		uint32_t wanted, free_ = 0, passcode = 0;

		if (!der_find(value, "pkofn", &many) || !der_number(many, &wanted) || wanted == 0 ||
		    !der_only(value, DER_SET, &from)) {
			return CREDENTIAL_NEEDS_UNKNOWN;
		}
		while (der_entry(&from, &key, &at, &broken)) {
			if (!der_is(key, "pkofn")) {
				enum credential_need need = credential_part_needs(key, at, true);

				free_ += need == CREDENTIAL_NEEDS_NOTHING;
				passcode += need == CREDENTIAL_NEEDS_PASSCODE;
			}
		}
		return broken ? CREDENTIAL_NEEDS_UNKNOWN : free_ >= wanted ? CREDENTIAL_NEEDS_NOTHING :
		       free_ + passcode >= wanted ? CREDENTIAL_NEEDS_PASSCODE : CREDENTIAL_NEEDS_BIOMETRY;
	}
	return CREDENTIAL_NEEDS_UNKNOWN;
}

/*
 * What the condition on a key asks for, as an app gave it with a secret in the keychain (SecAccessControl): true, or a
 * dictionary all of whose parts have to be met.
 */
static inline enum credential_need
credential_condition_needs(struct der condition, bool inner)
{
	enum credential_need most = CREDENTIAL_NEEDS_NOTHING;
	struct der from, name, value;
	bool broken = false, yes;

	if (der_bool(condition, &yes)) {
		return yes ? CREDENTIAL_NEEDS_NOTHING : CREDENTIAL_NEEDS_UNKNOWN;
	}
	if (!der_only(condition, DER_SET, &from) || from.length == 0) {
		return CREDENTIAL_NEEDS_UNKNOWN;
	}
	while (der_entry(&from, &name, &value, &broken)) {
		enum credential_need need = credential_part_needs(name, value, inner);

		most = need > most ? need : most;
	}
	return broken ? CREDENTIAL_NEEDS_UNKNOWN : most;
}

/* For the key store: is a condition met in the context an app's request came with (none: NULL)? */
static inline bool
credential_condition_met(struct credential_store *store, const uint8_t *id, struct der condition, uint64_t now)
{
	struct credential_context *context = id != NULL ? credential_find(store, id) : NULL;

	if (context != NULL) {
		credential_age(context, now);
	}
	switch (credential_condition_needs(condition, false)) {
	case CREDENTIAL_NEEDS_NOTHING:
		return true;
	case CREDENTIAL_NEEDS_PASSCODE:
		return context != NULL && context->right;
	default:
		return false;
	}
}

/*
 * Met or not, and the requirement: its kind, whether that is there, a word, how much more there is to it, and that. The
 * library insists on the length of each kind. With a finger as the kind LocalAuthentication looks for the sensor itself,
 * and tells the app that there is none.
 */
static inline int32_t
credential_answer(struct credential_store *store, struct credential_call *call, enum credential_need need, bool met)
{
	uint32_t kind = need == CREDENTIAL_NEEDS_BIOMETRY ? CREDENTIAL_TYPE_BIOMETRY : CREDENTIAL_TYPE_PASSCODE_RIGHT;
	uint32_t more = kind == CREDENTIAL_TYPE_BIOMETRY ? CREDENTIAL_REQUIREMENT_BIOMETRY : CREDENTIAL_REQUIREMENT_PASSCODE;

	if (call->out_room < 20 + more) {
		return CREDENTIAL_UNSUPPORTED;
	}
	if (met) {
		store->met++;
	} else {
		store->not_met++;
	}
	memset(call->out, 0, 20 + more);
	credential_put_word(call->out, met);
	credential_put_word(call->out + 4, kind);
	credential_put_word(call->out + 8, met ? 2 : 0);
	credential_put_word(call->out + 16, more);
	call->out_length = 20 + more;
	return CREDENTIAL_OK;
}

static inline struct credential_context *
credential_new(struct credential_store *store, const struct credential_call *call)
{
	struct credential_context *context = &store->contexts[0];

	for (size_t i = 0; i < CREDENTIAL_CONTEXTS; i++) {
		if (store->contexts[i].used) {
			credential_age(&store->contexts[i], call->now);
		}
	}
	for (size_t i = 0; i < CREDENTIAL_CONTEXTS; i++) {
		if (!store->contexts[i].used) {
			context = &store->contexts[i];
			break;
		}
		if (store->contexts[i].age < context->age) {
			context = &store->contexts[i];
		}
	}
	if (context->used) {
		store->pushed_out++;
		credential_drop(store, context);
	}
	context->used = true;
	memcpy(context->id, call->random, CREDENTIAL_ID);
	context->id[0] |= 1;                    /* (all zeroes is the library's word for "no context") */
	context->number = ++store->number;
	context->age = ++store->age;
	context->owner = call->owner;
	context->kept = call->command == CREDENTIAL_CREATE_KEPT;
	store->made++;
	return context;
}

static inline int32_t
credential_add(struct credential_store *store, struct credential_call *call)
{
	const uint8_t *credential = call->in + CREDENTIAL_ID;
	struct credential_context *context;
	uint32_t type, length;

	if (call->in_length < CREDENTIAL_ID + 32) {
		return CREDENTIAL_UNSUPPORTED;
	}
	type = credential_word(credential);
	length = credential_word(credential + 28);
	if (type == 0 || type >= CREDENTIAL_TYPES || length > call->in_length - CREDENTIAL_ID - 32) {
		return CREDENTIAL_UNSUPPORTED;
	}
	/* what says that somebody was recognised is not taken from a program's word */
	if (type == CREDENTIAL_TYPE_PASSCODE_RIGHT || type == CREDENTIAL_TYPE_PASSCODE_RIGHT2 || type == CREDENTIAL_TYPE_BIOMETRY) {
		return CREDENTIAL_UNSUPPORTED;
	}
	context = credential_find(store, call->in);
	if (context == NULL) {
		return CREDENTIAL_NOT_FOUND;
	}
	if (type == CREDENTIAL_TYPE_PASSPHRASE) {
		uint32_t purpose, bytes;
		struct credential_typed *typed;

		if (length < 8) {
			return CREDENTIAL_UNSUPPORTED;
		}
		purpose = credential_word(credential + 32);
		bytes = credential_word(credential + 36);
		if (bytes > length - 8 || bytes > CREDENTIAL_SECRET_MOST) {
			return CREDENTIAL_UNSUPPORTED;
		}
		typed = credential_typed_for(context, purpose);
		for (size_t i = 0; i < CREDENTIAL_SECRETS && typed == NULL; i++) {
			if (!context->typed[i].used) {
				typed = &context->typed[i];
			}
		}
		if (typed == NULL) {
			return CREDENTIAL_NO_ROOM;
		}
		if (purpose == 0) {
			credential_take_away(context, CREDENTIAL_TYPE_PASSCODE_RIGHT);  /* another one, not checked yet */
		}
		credential_wipe(typed, sizeof(*typed));
		typed->used = true;
		typed->purpose = purpose;
		typed->at = call->now;
		typed->length = (uint16_t)bytes;
		memcpy(typed->bytes, credential + 40, bytes);
	}
	context->has |= 1u << type;
	return CREDENTIAL_OK;
}

static inline struct credential_data *
credential_data_of(struct credential_store *store, const struct credential_context *context, uint32_t type)
{
	for (size_t i = 0; i < CREDENTIAL_DATA; i++) {
		if (store->data[i].used && &store->contexts[store->data[i].context] == context && store->data[i].type == type) {
			return &store->data[i];
		}
	}
	return NULL;
}

/* The place for one, instead of the one there was; NULL when there is no room. */
static inline struct credential_data *
credential_data_new(struct credential_store *store, const struct credential_context *context, uint32_t type, uint64_t now)
{
	struct credential_data *data = credential_data_of(store, context, type);

	for (size_t i = 0; i < CREDENTIAL_DATA && data == NULL; i++) {
		if (!store->data[i].used) {
			data = &store->data[i];
		}
	}
	if (data != NULL) {
		credential_wipe(data, sizeof(*data));
		data->used = true;
		data->context = (uint8_t)(context - store->contexts);
		data->type = type;
		data->at = now;
	}
	return data;
}

/* The seed a context's passcodes are sealed with, made when it is first needed. */
static inline struct credential_data *
credential_seed(struct credential_store *store, const struct credential_context *context, uint32_t type,
    const struct credential_call *call)
{
	struct credential_data *data = credential_data_of(store, context, type);

	if (data == NULL) {
		data = credential_data_new(store, context, type, call->now);
		if (data != NULL) {
			data->length = CREDENTIAL_SEED;
			memcpy(data->bytes, call->random, CREDENTIAL_SEED);
		}
	}
	return data;
}

/* Whether a command's parameters (how many; of each its number, its length, its bytes) say that the data is sealed. */
static inline bool
credential_says_sealed(const uint8_t *in, size_t length)
{
	uint32_t count;

	if (length < 4) {
		return false;
	}
	count = credential_word(in);
	in += 4;
	length -= 4;
	while (count-- > 0 && length >= 8) {
		uint32_t number = credential_word(in), bytes = credential_word(in + 4);

		if (bytes > length - 8) {
			return false;
		}
		if (number == CREDENTIAL_PARAMETER_FORM) {
			return bytes >= 1 && in[8] == CREDENTIAL_FORM_SEALED;
		}
		in += 8 + bytes;
		length -= 8 + bytes;
	}
	return false;
}

static inline int32_t
credential_set_data(struct credential_store *store, struct credential_call *call)
{
	uint8_t plain[CREDENTIAL_DATA_MOST];
	const uint8_t *bytes = call->in + CREDENTIAL_ID + 8;
	struct credential_context *context;
	struct credential_data *data;
	uint32_t type, length;

	if (call->in_length < CREDENTIAL_ID + 8) {
		return CREDENTIAL_UNSUPPORTED;
	}
	type = credential_word(call->in + CREDENTIAL_ID);
	length = credential_word(call->in + CREDENTIAL_ID + 4);
	if (type == 0 || type == CREDENTIAL_DATA_SEED || type == CREDENTIAL_DATA_SEED2 ||
	    length > call->in_length - CREDENTIAL_ID - 8) {
		return CREDENTIAL_UNSUPPORTED;
	}
	context = credential_find(store, call->in);
	if (context == NULL) {
		return CREDENTIAL_NOT_FOUND;
	}
	if (length != 0 && credential_data_is_passcode(type) &&
	    credential_says_sealed(bytes + length, call->in_length - CREDENTIAL_ID - 8 - length)) {
		const struct credential_data *seed = credential_data_of(store, context, CREDENTIAL_DATA_SEED);

		if (length > CREDENTIAL_DATA_MOST + CREDENTIAL_SEAL_MORE) {
			return CREDENTIAL_NO_ROOM;
		}
		/* (nothing is taken for a passcode that is not one) */
		if (seed == NULL || !credential_unseal(call->crypto, context->id, seed->bytes, bytes, length, plain)) {
			return CREDENTIAL_UNSUPPORTED;
		}
		bytes = plain;
		length -= CREDENTIAL_SEAL_MORE;
	}
	if (credential_data_is_passcode(type)) {
		context->none = length == 0;
	}
	if (length == 0) {
		data = credential_data_of(store, context, type);
		if (data != NULL) {
			credential_wipe(data, sizeof(*data));
		}
		return CREDENTIAL_OK;
	}
	if (length > CREDENTIAL_DATA_MOST) {
		return CREDENTIAL_NO_ROOM;
	}
	data = credential_data_new(store, context, type, call->now);
	if (data != NULL) {
		data->length = (uint16_t)length;
		memcpy(data->bytes, bytes, length);
	}
	credential_wipe(plain, sizeof(plain));
	return data == NULL ? CREDENTIAL_NO_ROOM : CREDENTIAL_OK;
}

static inline int32_t
credential_get_data(struct credential_store *store, struct credential_call *call)
{
	struct credential_context *context;
	struct credential_data *data, *seed = NULL;
	uint32_t type, property, length;

	if (call->in_length < CREDENTIAL_ID + 5) {
		return CREDENTIAL_UNSUPPORTED;
	}
	type = credential_word(call->in + CREDENTIAL_ID) & 0xffff;
	property = credential_word(call->in + CREDENTIAL_ID) >> 16;
	context = credential_find(store, call->in);
	if (context == NULL) {
		return CREDENTIAL_NOT_FOUND;
	}
	data = credential_data_of(store, context, type);
	if (data == NULL && property == 0 && (type == CREDENTIAL_DATA_SEED || type == CREDENTIAL_DATA_SEED2)) {
		data = credential_seed(store, context, type, call);
		if (data == NULL) {
			return CREDENTIAL_NO_ROOM;
		}
	}
	if (data == NULL || (property != 0 && property != CREDENTIAL_PROPERTY_AT)) {
		return CREDENTIAL_NOT_FOUND;
	}
	length = property != 0 ? 8 : data->length;
	if (property == 0 && credential_data_is_passcode(type) &&
	    credential_says_sealed(call->in + CREDENTIAL_ID + 5, call->in_length - CREDENTIAL_ID - 5)) {
		seed = credential_seed(store, context, CREDENTIAL_DATA_SEED, call);
		if (seed == NULL) {
			return CREDENTIAL_NO_ROOM;
		}
		length += CREDENTIAL_SEAL_MORE;
	}
	if (call->in[CREDENTIAL_ID + 4] != 0) {
		if (call->out_room < 4) {
			return CREDENTIAL_UNSUPPORTED;
		}
		credential_put_word(call->out, length);
		call->out_length = 4;
		return CREDENTIAL_OK;
	}
	if (property == 0 && type == CREDENTIAL_DATA_SECURE && !call->may_read_secure) {
		return CREDENTIAL_UNSUPPORTED;
	}
	if (call->out_room < length) {
		return CREDENTIAL_NO_ROOM;
	}
	if (property != 0) {
		credential_put_long(call->out, data->at);
	} else if (seed != NULL) {
		credential_seal(call->crypto, context->id, seed->bytes, call->random, data->bytes, data->length, call->out);
	} else {
		memcpy(call->out, data->bytes, data->length);
	}
	call->out_length = length;
	return CREDENTIAL_OK;
}

/*
 * There is no ratchet here and nothing starts one, which is what this says: Settings asks for its state before it changes
 * or removes a passcode, and gives up without an answer. (Stolen Device Protection cannot be had, then: it needs one.)
 */
static inline int32_t
credential_control(struct credential_call *call)
{
	const uint8_t *in = call->in + CREDENTIAL_ID + 4;

	/* (as iOS sends it: with no parameters) */
	if (call->in_length < CREDENTIAL_ID + 4 + 4 + 8 || credential_word(in - 4) != 0 || credential_word(in) < 8 ||
	    credential_word(in + 4) != CREDENTIAL_RATCHET) {
		return CREDENTIAL_UNSUPPORTED;
	}
	switch (credential_word(in + 8)) {
	case CREDENTIAL_RATCHET_RESET:
		return CREDENTIAL_OK;
	case CREDENTIAL_RATCHET_STATE:
		if (call->out_room < 4 + CREDENTIAL_RATCHET_LENGTH) {
			return CREDENTIAL_UNSUPPORTED;
		}
		memset(call->out, 0, 4 + CREDENTIAL_RATCHET_LENGTH);
		credential_put_word(call->out, CREDENTIAL_RATCHET_LENGTH);
		call->out_length = 4 + CREDENTIAL_RATCHET_LENGTH;
		return CREDENTIAL_OK;
	default:
		return CREDENTIAL_UNSUPPORTED;
	}
}

/*
 * What coreauthd asks before it makes a context: with no answer it takes the pool for full and drops somebody's. The other
 * variables are settings iOS keeps there (whether Stolen Device Protection is on, ...). None was ever set, which is an
 * answer, where an error keeps Settings from changing a passcode; and none can be (0x2c is refused): what is set is to
 * outlast a restart, and nothing here would do as it says.
 */
static inline int32_t
credential_get_variable(const struct credential_store *store, struct credential_call *call)
{
	uint32_t kept = 0, disposable = 0;

	if (call->in_length < 4) {
		return CREDENTIAL_UNSUPPORTED;
	}
	switch (credential_word(call->in)) {
	case CREDENTIAL_VARIABLE_POOLS:
		if (call->out_room < 26) {
			return CREDENTIAL_UNSUPPORTED;
		}
		for (size_t i = 0; i < CREDENTIAL_CONTEXTS; i++) {
			if (store->contexts[i].used) {
				kept += store->contexts[i].kept;
				disposable += !store->contexts[i].kept;
			}
		}
		memset(call->out, 0, 26);
		credential_put_word(call->out, CREDENTIAL_CONTEXTS | CREDENTIAL_DISPOSABLE << 16);
		credential_put_word(call->out + 4, (kept + disposable) | kept << 16);
		credential_put_word(call->out + 8, disposable);
		call->out_length = 26;
		return CREDENTIAL_OK;
	case CREDENTIAL_VARIABLE_NOW:
		if (call->out_room < 8) {
			return CREDENTIAL_UNSUPPORTED;
		}
		credential_put_long(call->out, call->now);
		call->out_length = 8;
		return CREDENTIAL_OK;
	default:
		return CREDENTIAL_NOT_FOUND;
	}
}

static inline int32_t
credential_command(struct credential_store *store, struct credential_call *call)
{
	struct credential_context *context;
	uint32_t type;
	size_t length;
	enum credential_need need;

	call->out_length = 0;
	credential_age_data(store, call->now);
	switch (call->command) {
	case CREDENTIAL_CREATE_OLD:
	case CREDENTIAL_CREATE:
	case CREDENTIAL_CREATE_KEPT:
		length = call->command == CREDENTIAL_CREATE_OLD ? CREDENTIAL_ID + 1 : CREDENTIAL_ID + 5;
		if (call->out_room < length) {
			return CREDENTIAL_UNSUPPORTED;
		}
		context = credential_new(store, call);
		memcpy(call->out, context->id, CREDENTIAL_ID);
		call->out[CREDENTIAL_ID] = 0;
		if (length > CREDENTIAL_ID + 1) {
			credential_put_word(call->out + CREDENTIAL_ID + 1, context->number);
		}
		call->out_length = length;
		return CREDENTIAL_OK;
	case CREDENTIAL_PROBE:
		if (call->out_room < 1) {
			return CREDENTIAL_UNSUPPORTED;
		}
		call->out[0] = 0;
		call->out_length = 1;
		return CREDENTIAL_OK;
	case CREDENTIAL_REPLACE:
		if (call->in_length < CREDENTIAL_ID + 4 || credential_word(call->in + CREDENTIAL_ID) != CREDENTIAL_TYPE_PASSPHRASE) {
			return CREDENTIAL_UNSUPPORTED;
		}
		return credential_add(store, call);
	case CREDENTIAL_ADD:
		return credential_add(store, call);
	case CREDENTIAL_SET_DATA:
		return credential_set_data(store, call);
	case CREDENTIAL_GET_DATA:
		return credential_get_data(store, call);
	case CREDENTIAL_GET_VARIABLE:
		return credential_get_variable(store, call);
	case CREDENTIAL_CONTROL:
		return credential_control(call);
	case CREDENTIAL_DELETE:
	case CREDENTIAL_VERIFY:
	case CREDENTIAL_CONDITION:
	case CREDENTIAL_CONTAINS:
	case CREDENTIAL_REMOVE_VALUE:
	case CREDENTIAL_REMOVE_TYPE:
	case CREDENTIAL_CONTAINS_PURPOSE:
	case CREDENTIAL_REMOVE_PURPOSE:
	case CREDENTIAL_OPEN_OLD:
	case CREDENTIAL_OPEN:
	case CREDENTIAL_SHARE:
		break;
	default:
		return CREDENTIAL_UNSUPPORTED;
	}

	/* the rest are about a context there is */
	if (call->in_length < CREDENTIAL_ID) {
		return CREDENTIAL_UNSUPPORTED;
	}
	context = credential_find(store, call->in);
	if (context != NULL) {
		credential_age(context, call->now);
	}
	switch (call->command) {
	case CREDENTIAL_DELETE:
		if (context != NULL) {
			credential_drop(store, context);
		}
		return CREDENTIAL_OK;
	case CREDENTIAL_OPEN_OLD:
	case CREDENTIAL_OPEN:
		length = call->command == CREDENTIAL_OPEN_OLD ? 5 : 9;
		if (call->out_room < length) {
			return CREDENTIAL_UNSUPPORTED;
		}
		memset(call->out, 0, length);
		if (context != NULL) {
			context->shared = true;
			credential_put_word(call->out, 1);
			if (length == 9) {
				credential_put_word(call->out + 5, context->number);
			}
		}
		call->out_length = length;
		return CREDENTIAL_OK;
	case CREDENTIAL_VERIFY:
		/* (a policy with no context to meet it in is not met, which is an answer) */
		for (length = 0; CREDENTIAL_ID + length < call->in_length && call->in[CREDENTIAL_ID + length] != 0; length++) {
		}
		need = credential_policy_needs(call->in + CREDENTIAL_ID, length);
		return credential_answer(store, call, need, need == CREDENTIAL_NEEDS_PASSCODE && context != NULL && context->right &&
		    CREDENTIAL_ID + length < call->in_length);
	case CREDENTIAL_CONDITION: {
		struct der condition;

		if (call->in_length < CREDENTIAL_ID + 4) {
			return CREDENTIAL_UNSUPPORTED;
		}
		condition.bytes = call->in + CREDENTIAL_ID + 4;
		condition.length = credential_word(call->in + CREDENTIAL_ID);
		if (condition.length > call->in_length - CREDENTIAL_ID - 4) {
			return CREDENTIAL_UNSUPPORTED;
		}
		need = credential_condition_needs(condition, false);
		if (need == CREDENTIAL_NEEDS_UNKNOWN) {
			return CREDENTIAL_UNSUPPORTED;
		}
		return credential_answer(store, call, need, need == CREDENTIAL_NEEDS_NOTHING ||
		    (need == CREDENTIAL_NEEDS_PASSCODE && context != NULL && context->right));
	}
	default:
		break;
	}
	if (context == NULL) {
		return CREDENTIAL_NOT_FOUND;
	}
	switch (call->command) {
	case CREDENTIAL_SHARE:
		context->shared = true;
		return CREDENTIAL_OK;
	case CREDENTIAL_CONTAINS_PURPOSE:
	case CREDENTIAL_REMOVE_PURPOSE: {
		struct credential_typed *typed;

		if (call->in_length < CREDENTIAL_ID + 4 ||
		    (call->command == CREDENTIAL_CONTAINS_PURPOSE && call->out_room < 4)) {
			return CREDENTIAL_UNSUPPORTED;
		}
		typed = credential_typed_for(context, credential_word(call->in + CREDENTIAL_ID));
		if (call->command == CREDENTIAL_CONTAINS_PURPOSE) {
			credential_put_word(call->out, typed != NULL);
			call->out_length = 4;
		} else if (typed != NULL) {
			credential_untype(context, typed);
		}
		return CREDENTIAL_OK;
	}
	case CREDENTIAL_REMOVE_VALUE:
	case CREDENTIAL_REMOVE_TYPE:
	case CREDENTIAL_CONTAINS:
		if (call->in_length < CREDENTIAL_ID + 4) {
			return CREDENTIAL_UNSUPPORTED;
		}
		type = credential_word(call->in + CREDENTIAL_ID);
		if (type == 0 || type >= CREDENTIAL_TYPES) {
			return CREDENTIAL_UNSUPPORTED;
		}
		if (call->command != CREDENTIAL_CONTAINS) {
			credential_take_away(context, type);
			return CREDENTIAL_OK;
		}
		if (call->out_room < 4) {
			return CREDENTIAL_UNSUPPORTED;
		}
		credential_put_word(call->out, (context->has >> type) & 1);
		call->out_length = 4;
		return CREDENTIAL_OK;
	default:
		return CREDENTIAL_UNSUPPORTED;
	}
}

#endif /* HAKIOS_CREDENTIAL_CORE_H */
