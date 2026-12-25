/*
 * The key store's keys with a condition ("reference keys", aks_ref_key_* of Apple's libaks: selector 0x2b, a dictionary in
 * DER each way), apart from the kernel, so that the host tests it (workbench/refkey_test.c). The keychain asks for one
 * for every secret an app stores behind the owner's passcode, finger or face (SecAccessControl): the login of a bank's
 * app or a password manager. The key comes back as a "blob", which the keychain keeps, and which says which condition has
 * to be met for what: reading ("od"), storing ("oe"), deleting ("odel"), "dacl" for the rest.
 *
 * What it is and is not. The condition is kept: no program gets a secret out of here before the passcode was found right
 * in the context that comes with its request (credential_core.h), nor while the screen is locked when the secret is one
 * for an open phone. But there is no hardware that keeps a key to itself, and the data volume is not encrypted: the key is
 * made from the blob and from what is written below, so it keeps nothing from somebody who reads the phone's flash. The
 * signature on the blob is there to notice a damaged one, not a forged one.
 *
 * Only what the keychain uses: keys for sealing. Those that sign (keys "of the Secure Enclave", by which a server knows
 * a real iPhone) are refused.
 *
 * The dictionaries and the answers were first worked out by the UniXNU contributors (AppleKeyStoreState,
 * NativeKeyStoreRefKey.h, BSD-2-Clause-Patent), who refuse keys that ask for a passcode; this is written anew after them
 * and after libaks and securityd of iOS 27.3.1.
 */
#ifndef HAKIOS_REFKEY_CORE_H
#define HAKIOS_REFKEY_CORE_H

#include "credential_core.h"
#include "der_core.h"

#define REFKEY_PLAIN_MOST       4096
#define REFKEY_REQUEST_MOST     16384           /* a request, and an answer */
#define REFKEY_ID               16
#define REFKEY_SIGNATURE        16
#define REFKEY_NAMED            (4 + REFKEY_ID + REFKEY_SIGNATURE)
#define REFKEY_SEALED_MORE      (4 + CREDENTIAL_SEAL_NONCE + CREDENTIAL_SEAL_TAG)

/* what securityd makes of each */
#define REFKEY_OK               0
#define REFKEY_ASK              ((int32_t)0xe007c008)   /* the condition is not met: the owner is asked, then tried again */
#define REFKEY_LOCKED           ((int32_t)0xe00002e2)   /* not while the screen is locked */
#define REFKEY_UNAVAILABLE      ((int32_t)0xe00002f0)   /* never on this phone */
#define REFKEY_DAMAGED          ((int32_t)0xe007c013)
#define REFKEY_BAD              ((int32_t)0xe00002c2)
#define REFKEY_UNSUPPORTED      ((int32_t)0xe00002c7)

/* what the kernel, or the host's test, brings */
struct refkey_host {
	bool passcode;                  /* there is one */
	bool locked;
	/* the condition is met in the context of this name (none: NULL) */
	bool (*met)(const uint8_t *id, struct der condition);
	const uint8_t *random;          /* REFKEY_ID + CREDENTIAL_SEAL_NONCE bytes nobody can guess */
	const struct credential_crypto *crypto;
};

struct refkey {
	uint32_t class_;
	uint8_t id[REFKEY_ID];
	struct der external;            /* the condition and whatever else came with it, as it came; may be none */
};

/* The protection classes as libaks numbers them, of which only the low five bits are the class: when a key may be used. */
static inline int32_t
refkey_class_allows(const struct refkey_host *host, uint32_t class_)
{
	switch (class_ & 0x1f) {
	case 12:                        /* only with a passcode, and an open phone */
		if (!host->passcode) {
			return REFKEY_UNAVAILABLE;
		}
		return host->locked ? REFKEY_LOCKED : REFKEY_OK;
	case 6:                         /* an open phone; the same, this device only */
	case 9:
		return host->locked ? REFKEY_LOCKED : REFKEY_OK;
	case 7:                         /* after the first unlock: nothing here waits for it; always */
	case 8:
	case 10:
	case 11:
		return REFKEY_OK;
	default:
		return REFKEY_BAD;
	}
}

/* The conditions in what came with the key; none: there is no "acl", and all is allowed. */
static inline int32_t
refkey_conditions(struct der external, struct der *conditions)
{
	struct der inside;

	conditions->bytes = NULL;
	conditions->length = 0;
	if (external.length == 0) {
		return REFKEY_OK;
	}
	if (der_only(external, DER_OCTETS, &inside)) {
		external = inside;
		if (external.length == 0) {
			return REFKEY_OK;
		}
	}
	if (!der_only(external, DER_SET, &inside)) {
		return REFKEY_BAD;
	}
	if (der_find(external, "acl", conditions) && !der_only(*conditions, DER_SET, &inside)) {
		return REFKEY_BAD;
	}
	return REFKEY_OK;
}

/* Whether an operation is allowed now; no operation: whether this phone can ever keep all of the conditions. */
static inline int32_t
refkey_allows(const struct refkey_host *host, struct der external, const char *operation, const uint8_t *context)
{
	struct der conditions, from, name, value, chosen = { NULL, 0 }, rest = { NULL, 0 };
	bool broken = false, any = false, yes;
	int32_t error = refkey_conditions(external, &conditions);

	if (error != REFKEY_OK || conditions.length == 0) {
		return error;
	}
	if (!der_only(conditions, DER_SET, &from)) {
		return REFKEY_BAD;
	}
	while (der_entry(&from, &name, &value, &broken)) {
		if (der_is(name, "prp")) {
			/* a password of the app's own goes into the key: there is nothing for that here */
			if (!der_bool(value, &yes) || yes) {
				return REFKEY_UNAVAILABLE;
			}
			continue;
		}
		if (name.length < 2 || (name.bytes[0] != 'o' && !der_is(name, "dacl"))) {
			return REFKEY_UNAVAILABLE;      /* something else that is asked for, and would not be kept */
		}
		any = true;
		if (operation == NULL) {
			if (!der_bool(value, &yes) && credential_condition_needs(value, false) == CREDENTIAL_NEEDS_UNKNOWN) {
				return REFKEY_UNAVAILABLE;
			}
		} else if (der_is(name, operation)) {
			chosen = value;
		} else if (der_is(name, "dacl")) {
			rest = value;
		}
	}
	if (broken) {
		return REFKEY_BAD;
	}
	if (!any || operation == NULL) {
		return REFKEY_OK;
	}
	if (chosen.length == 0) {
		chosen = rest;
	}
	if (chosen.length == 0 || credential_condition_needs(chosen, false) == CREDENTIAL_NEEDS_UNKNOWN) {
		return REFKEY_UNAVAILABLE;
	}
	return host->met(context, chosen) ? REFKEY_OK : REFKEY_ASK;
}

/* What a key is made from, for one use of it. */
static inline void
refkey_make(const struct refkey_host *host, const struct refkey *key, uint8_t use, uint8_t out[32])
{
	static const uint8_t label[] = "HakiOS reference key";
	uint8_t from[1 + 4 + REFKEY_ID];

	from[0] = use;
	credential_put_word(from + 1, key->class_);
	memcpy(from + 5, key->id, REFKEY_ID);
	host->crypto->hmac_sha256(label, sizeof(label) - 1, from, sizeof(from), out);
}

static inline void
refkey_sign(const struct refkey_host *host, const struct refkey *key, uint8_t signature[REFKEY_SIGNATURE])
{
	uint8_t secret[32], sum[32];

	refkey_make(host, key, 1, secret);
	host->crypto->hmac_sha256(secret, sizeof(secret), key->external.bytes, key->external.length, sum);
	memcpy(signature, sum, REFKEY_SIGNATURE);
	credential_wipe(secret, sizeof(secret));
}

static const uint8_t refkey_mark[4] = { 'H', 'K', 'r', 'k' };           /* a key's */
static const uint8_t refkey_seal_mark[4] = { 'H', 'K', 'r', 's' };      /* what was sealed with one */

/* The blob: { "rk": { "bc": class, "kt": 0, "kv": 1, "id": mark, name, signature }, "ed": what came with it } */
static inline void
refkey_put(const struct refkey_host *host, const struct refkey *key, struct der_out *out)
{
	uint8_t named[REFKEY_NAMED];
	size_t end = out->at, entry, inner;
	bool external_last;

	memcpy(named, refkey_mark, 4);
	memcpy(named + 4, key->id, REFKEY_ID);
	refkey_sign(host, key, named + 4 + REFKEY_ID);
	/* (a SET is in the order of its bytes, so by length first; the key's own part has at most 80) */
	external_last = key->external.length > 80;
	if (external_last) {
		entry = out->at;
		der_put(out, key->external.bytes, key->external.length);
		der_put_name(out, "ed", entry);
	}
	entry = out->at;
	der_put(out, named, sizeof(named));
	der_put_head(out, DER_OCTETS, sizeof(named));
	der_put_name(out, "id", entry);
	der_put_number(out, "kv", 1);
	der_put_number(out, "kt", 0);
	der_put_number(out, "bc", key->class_);
	inner = entry - out->at;
	der_put_head(out, DER_SET, inner);
	der_put_name(out, "rk", entry);
	if (!external_last && key->external.length > 0) {
		entry = out->at;
		der_put(out, key->external.bytes, key->external.length);
		der_put_name(out, "ed", entry);
	}
	der_put_head(out, DER_SET, end - out->at);
}

static inline int32_t
refkey_get(const struct refkey_host *host, struct der blob, struct refkey *key)
{
	struct der inner, at, named;
	uint8_t signature[REFKEY_SIGNATURE], wrong = 0;
	uint32_t number;

	memset(key, 0, sizeof(*key));
	if (!der_find(blob, "rk", &inner) || !der_find(inner, "bc", &at) || !der_number(at, &key->class_) ||
	    !der_find(inner, "kt", &at) || !der_number(at, &number) || number != 0 ||
	    !der_find(inner, "kv", &at) || !der_number(at, &number) || number != 1 ||
	    !der_find(inner, "id", &at) || !der_only(at, DER_OCTETS, &named) || named.length != REFKEY_NAMED ||
	    memcmp(named.bytes, refkey_mark, 4) != 0) {
		return REFKEY_DAMAGED;
	}
	memcpy(key->id, named.bytes + 4, REFKEY_ID);
	if (der_find(blob, "ed", &at)) {
		key->external = at;
	}
	refkey_sign(host, key, signature);
	for (size_t i = 0; i < REFKEY_SIGNATURE; i++) {
		wrong |= signature[i] ^ named.bytes[4 + REFKEY_ID + i];
	}
	return wrong == 0 ? REFKEY_OK : REFKEY_DAMAGED;
}

/* A new key: allowed on this phone, and signed. */
static inline int32_t
refkey_new(const struct refkey_host *host, struct der request, struct refkey *key)
{
	struct der at;
	uint32_t type;
	int32_t error;

	memset(key, 0, sizeof(*key));
	if (!der_find(request, "bc", &at) || !der_number(at, &key->class_) || !der_find(request, "kt", &at) ||
	    !der_number(at, &type)) {
		return REFKEY_BAD;
	}
	if (type != 0) {
		return REFKEY_UNSUPPORTED;
	}
	if (der_find(request, "ed", &at) || der_find(request, "ad", &at)) {
		key->external = at;
	}
	error = refkey_class_allows(host, key->class_);
	if (error == REFKEY_OK) {
		error = refkey_allows(host, key->external, NULL, NULL);
	}
	memcpy(key->id, host->random, REFKEY_ID);
	return error;
}

/* octets: a mark, the nonce, what is sealed, its tag */
static inline int32_t
refkey_seal(const struct refkey_host *host, const struct refkey *key, struct der request, struct der_out *out)
{
	const uint8_t *nonce = host->random + REFKEY_ID;
	uint8_t secret[32];
	struct der at, plain;

	if (!der_find(request, "d", &at) || !der_only(at, DER_OCTETS, &plain) || plain.length > REFKEY_PLAIN_MOST) {
		return REFKEY_BAD;
	}
	if (out->full || out->at < plain.length + CREDENTIAL_SEAL_TAG) {
		return REFKEY_BAD;
	}
	refkey_make(host, key, 2, secret);
	out->at -= plain.length + CREDENTIAL_SEAL_TAG;
	credential_gcm(host->crypto, secret, nonce, true, plain.bytes, plain.length, out->bytes + out->at,
	    out->bytes + out->at + plain.length);
	credential_wipe(secret, sizeof(secret));
	der_put(out, nonce, CREDENTIAL_SEAL_NONCE);
	der_put(out, refkey_seal_mark, sizeof(refkey_seal_mark));
	der_put_head(out, DER_OCTETS, plain.length + REFKEY_SEALED_MORE);
	return REFKEY_OK;
}

static inline int32_t
refkey_open(const struct refkey_host *host, const struct refkey *key, struct der request, struct der_out *out)
{
	uint8_t secret[32], tag[CREDENTIAL_SEAL_TAG], wrong = 0;
	const uint8_t *body;
	struct der at, sealed;
	size_t length;

	if (!der_find(request, "d", &at) || !der_only(at, DER_OCTETS, &sealed) || sealed.length < REFKEY_SEALED_MORE ||
	    sealed.length - REFKEY_SEALED_MORE > REFKEY_PLAIN_MOST || memcmp(sealed.bytes, refkey_seal_mark, 4) != 0) {
		return REFKEY_DAMAGED;
	}
	length = sealed.length - REFKEY_SEALED_MORE;
	body = sealed.bytes + 4 + CREDENTIAL_SEAL_NONCE;
	if (out->full || out->at < length) {
		return REFKEY_BAD;
	}
	refkey_make(host, key, 2, secret);
	out->at -= length;
	credential_gcm(host->crypto, secret, sealed.bytes + 4, false, body, length, out->bytes + out->at, tag);
	credential_wipe(secret, sizeof(secret));
	for (size_t i = 0; i < CREDENTIAL_SEAL_TAG; i++) {
		wrong |= tag[i] ^ body[length + i];
	}
	if (wrong != 0) {
		credential_wipe(out->bytes + out->at, length);
		return REFKEY_DAMAGED;
	}
	der_put_head(out, DER_OCTETS, length);
	return REFKEY_OK;
}

/* One request; the answer is what is in out from out->at on. */
static inline int32_t
refkey_request(const struct refkey_host *host, const uint8_t *bytes, size_t length, struct der_out *out)
{
	struct der request = { bytes, length }, at, name, handle;
	const uint8_t *context = NULL;
	const char *operation;
	struct refkey key;
	size_t end = out->at, middle;
	int32_t error;
	bool open;

	if (!der_find(request, "o", &at) || !der_only(at, DER_TEXT, &name)) {
		return REFKEY_BAD;
	}
	/* (the context's name; what the library adds to it is not needed) */
	if (der_find(request, "acmh", &at) && der_only(at, DER_OCTETS, &handle) && handle.length >= CREDENTIAL_ID) {
		context = handle.bytes;
	}
	if (der_is(name, "oc") || der_is(name, "ocwe") || der_is(name, "ocww")) {
		error = refkey_new(host, request, &key);
		if (error == REFKEY_OK && !der_is(name, "oc")) {
			error = refkey_allows(host, key.external, "oe", context);
		}
		if (error != REFKEY_OK) {
			return error;
		}
		refkey_put(host, &key, out);
		if (!der_is(name, "oc")) {
			/* both at once: the sealed bytes and the key, each in octets */
			der_put_head(out, DER_OCTETS, end - out->at);
			middle = out->at;
			error = refkey_seal(host, &key, request, out);
			der_put_head(out, DER_OCTETS, middle - out->at);
			der_put_head(out, DER_SEQUENCE, end - out->at);
		}
	} else {
		open = der_is(name, "od") || der_is(name, "ouw");
		operation = open ? "od" : der_is(name, "oe") || der_is(name, "ow") ? "oe" : der_is(name, "odel") ? "odel" : NULL;
		if (operation == NULL) {
			return REFKEY_UNSUPPORTED;
		}
		if (!der_find(request, "rk", &at)) {
			return REFKEY_BAD;
		}
		error = refkey_get(host, at, &key);
		/* (one can be thrown away whatever the phone's state) */
		if (error == REFKEY_OK && !der_is(name, "odel")) {
			error = refkey_class_allows(host, key.class_);
		}
		if (error == REFKEY_OK) {
			error = refkey_allows(host, key.external, operation, context);
		}
		if (error == REFKEY_OK && !der_is(name, "odel")) {
			error = open ? refkey_open(host, &key, request, out) : refkey_seal(host, &key, request, out);
		}
	}
	if (error == REFKEY_OK && out->full) {
		error = REFKEY_BAD;
	}
	return error;
}

#endif /* HAKIOS_REFKEY_CORE_H */
