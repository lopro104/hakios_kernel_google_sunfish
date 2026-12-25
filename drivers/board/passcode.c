/*
 * The screen's passcode: its record in the phone's flash, the check of a try, and what the stand-ins of Apple's key
 * store and credential manager ask (drivers/iokit/MiniAppleKeyStore.cpp, MiniCredentialManager.cpp). passcode_core.h has
 * the rules, and says what this protects from and what it does not.
 *
 *   passcode=N              0: this phone has none, whatever its record says (the way back in, from the loader's command
 *                           line); 1: the passcode is there to be set, and with one the screen is locked after a start
 *   kern.hakios.passcode    what there is of it: set, locked, the wrong tries, the seconds to wait
 *   kern.hakios.passcode_forget  =1 by root: the passcode is forgotten, the other way back in (SSH)
 *
 * SpringBoard counts the wrong tries of the lock screen itself as well (~mobile/Library/SpringBoard/LockoutStateJournal.plist)
 * and gives the phone up after eleven. A right passcode clears that count, forgetting one here does not.
 *
 * The passcode itself is never kept and never logged.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/random.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <corecrypto/cchmac.h>
#include <corecrypto/ccsha2.h>
#include <libkern/crypto/aes.h>
#include <libkern/crypto/register_crypto.h>

#include "passcode_core.h"

#define PASSCODE_FOLDER "/private/var/hakios"           /* there once the data volume is (init/init.c) */
#define PASSCODE_FILE   PASSCODE_FOLDER "/passcode"
#define PASSCODE_PREPARED_SECONDS 60                    /* how long one that was only prepared can still become the one */

/* (declared again in drivers/iokit/MiniDrivers.h, which does not see this folder's headers) */
int board_passcode_on(void);
void board_passcode_state(uint32_t state[4]);
void board_passcode_lock(void);
int board_passcode_keys_shut(void);
int board_passcode_check(const void *passcode, uint32_t length, int unlock);
int board_passcode_change(const void *old, uint32_t old_length, const void *passcode, uint32_t length, int later);
int board_passcode_prepared(int keep);
/* the key store's: tells iOS that something of it changed */
extern void board_passcode_changed(void);

SYSCTL_DECL(_kern_hakios);

static LCK_GRP_DECLARE(passcode_group, "hakios_passcode");
static LCK_MTX_DECLARE(passcode_lock, &passcode_group);         /* passcode_now; held for moments only: iOS asks a lot */
static LCK_MTX_DECLARE(passcode_try_lock, &passcode_group);     /* one try or change at a time, the derivation in it */
static struct passcode passcode_now;
static struct passcode passcode_prepared;                       /* the next one, not yet valid: passcode_try_lock */
static uint64_t passcode_prepared_until;                        /* seconds; 0 none */
static uint64_t passcode_looked;                                /* when the record was last looked for, seconds */
static uint32_t passcode_derive_ms;

static TUNABLE(uint32_t, passcode_arg, "passcode", 0);

int
board_passcode_on(void)
{
	return passcode_arg != 0;
}

static uint64_t
passcode_milliseconds(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static uint64_t
passcode_seconds(void)
{
	return passcode_milliseconds() / 1000;
}

/* ---- the derivation ---- */

struct passcode_keyed {
	cchmac_ctx_decl(CCSHA256_STATE_SIZE, CCSHA256_BLOCK_SIZE, hmac);
};

/* (the context with the key in it is copied, so the key is hashed once and not 100000 times) */
static void
passcode_hmac_sha256(const void *keyed, const uint8_t *message, size_t length, uint8_t *out)
{
	struct passcode_keyed one = *(const struct passcode_keyed *)keyed;

	cchmac_update(ccsha256_di(), one.hmac, length, message);
	cchmac_final(ccsha256_di(), one.hmac, out);
}

static void
passcode_make_key(const void *passcode, uint32_t length, const uint8_t *salt, uint32_t rounds, uint8_t *key)
{
	struct passcode_keyed keyed;
	uint64_t start = passcode_milliseconds();

	cchmac_init(ccsha256_di(), keyed.hmac, length, passcode);
	passcode_derive(passcode_hmac_sha256, &keyed, salt, rounds, key);
	memset_s(&keyed, sizeof(keyed), 0, sizeof(keyed));
	passcode_derive_ms = (uint32_t)(passcode_milliseconds() - start);
}

/* ---- for the credential manager (drivers/iokit/credential_seal.h) ---- */

void board_credential_hmac_sha256(const uint8_t *key, size_t key_length, const uint8_t *message, size_t length, uint8_t out[32]);
void board_credential_aes256(const uint8_t key[32], const uint8_t in[16], uint8_t out[16]);

void
board_credential_hmac_sha256(const uint8_t *key, size_t key_length, const uint8_t *message, size_t length, uint8_t out[32])
{
	cchmac(ccsha256_di(), key_length, key, length, message, out);
}

/* (one block from a start of zeroes: CBC is ECB then) */
void
board_credential_aes256(const uint8_t key[32], const uint8_t in[16], uint8_t out[16])
{
	static const uint8_t zeroes[16];
	aes_encrypt_ctx context;

	aes_encrypt_key256(key, &context);
	aes_encrypt_cbc(in, zeroes, 1, out, &context);
	memset_s(&context, sizeof(context), 0, sizeof(context));
}

/* ---- the record ---- */

static int
passcode_store(const struct passcode *p)
{
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	char text[PASSCODE_RECORD];
	int error, resid = 0;

	passcode_to_record(p, text);
	error = vnode_open(PASSCODE_FILE, O_CREAT | FWRITE | O_NOFOLLOW, 0600, 0, &vnode, context);
	if (error == 0) {
		error = vn_rdwr(UIO_WRITE, vnode, text, sizeof(text), 0, UIO_SYSSPACE, IO_UNIT | IO_SYNC, vfs_context_ucred(context),
		    &resid, vfs_context_proc(context));
		if (error == 0 && resid != 0) {
			error = EIO;
		}
		if (error == 0) {
			error = VNOP_FSYNC(vnode, MNT_WAIT, context);
		}
		vnode_close(vnode, FWRITE, context);
	}
	memset_s(text, sizeof(text), 0, sizeof(text));
	if (error != 0) {
		printf("passcode: its record cannot be written (%d)\n", error);
	}
	return error;
}

/* The record, once the data volume is there: looked for once a second until then. */
static void
passcode_read(void)
{
	vfs_context_t context = vfs_context_kernel();
	struct passcode read = { .known = PASSCODE_NONE };
	vnode_t vnode = NULLVP;
	char text[PASSCODE_RECORD];
	int error, resid = 0;
	uint64_t now = passcode_seconds();

	lck_mtx_lock(&passcode_lock);
	if (passcode_now.known != PASSCODE_UNREAD || passcode_looked == now) {
		lck_mtx_unlock(&passcode_lock);
		return;
	}
	passcode_looked = now;
	lck_mtx_unlock(&passcode_lock);

	error = vnode_open(PASSCODE_FILE, FREAD | O_NOFOLLOW, 0, 0, &vnode, context);
	if (error == 0) {
		error = vn_rdwr(UIO_READ, vnode, text, sizeof(text), 0, UIO_SYSSPACE, 0, vfs_context_ucred(context), &resid,
		    vfs_context_proc(context));
		vnode_close(vnode, FREAD, context);
		if (error != 0 || !passcode_from_record(&read, text, sizeof(text) - (size_t)resid, now)) {
			printf("passcode: its record is damaged (%d): there is none until one is set\n", error);
		}
		memset_s(text, sizeof(text), 0, sizeof(text));
	} else {
		vnode_t folder = NULLVP;

		if (error != ENOENT || vnode_lookup(PASSCODE_FOLDER, 0, &folder, context) != 0) {
			return;         /* no data volume yet */
		}
		vnode_put(folder);
	}
	lck_mtx_lock(&passcode_lock);
	if (passcode_now.known == PASSCODE_UNREAD) {
		passcode_now = read;
		printf("passcode: %s\n", read.known == PASSCODE_SET ? "set, the screen starts locked" : "none");
	}
	lck_mtx_unlock(&passcode_lock);
	memset_s(&read, sizeof(read), 0, sizeof(read));
}

/* A copy of it as it is, for what only reads. */
static struct passcode
passcode_copy(void)
{
	struct passcode copy;

	if (!board_passcode_on()) {
		return (struct passcode){ .known = PASSCODE_NONE };
	}
	if (passcode_now.known == PASSCODE_UNREAD) {
		passcode_read();
	}
	lck_mtx_lock(&passcode_lock);
	copy = passcode_now;
	lck_mtx_unlock(&passcode_lock);
	return copy;
}

/* ---- what the key store and the credential manager ask ---- */

/* the flags iOS reads, the lock state, the wrong tries, the seconds until one is taken again */
void
board_passcode_state(uint32_t state[4])
{
	struct passcode copy = passcode_copy();

	state[0] = passcode_flags(&copy);
	state[1] = passcode_lock_state(&copy);
	state[2] = passcode_failures_told(&copy);
	state[3] = passcode_wait_left(&copy, passcode_seconds());
	memset_s(&copy, sizeof(copy), 0, sizeof(copy));
}

void
board_passcode_lock(void)
{
	bool changed;

	(void)passcode_copy();
	lck_mtx_lock(&passcode_lock);
	changed = board_passcode_on() && passcode_now.known == PASSCODE_SET && !passcode_now.locked;
	if (changed) {
		passcode_now.locked = true;
		passcode_now.locked_at = passcode_seconds();
	}
	lck_mtx_unlock(&passcode_lock);
	if (changed) {
		board_passcode_changed();
	}
}

/* the keychain items for an open phone only are out of reach */
int
board_passcode_keys_shut(void)
{
	struct passcode copy = passcode_copy();
	int shut = passcode_keys_shut(&copy, passcode_seconds());

	memset_s(&copy, sizeof(copy), 0, sizeof(copy));
	return shut;
}

/* passcode_try_lock held */
static int
passcode_try(const void *passcode, uint32_t length, bool unlock, bool *changed)
{
	struct passcode copy = passcode_copy();
	uint8_t key[PASSCODE_KEY];
	bool right, keep;

	*changed = false;
	if (length > PASSCODE_LONGEST) {
		return EINVAL;
	}
	if (copy.known != PASSCODE_SET) {
		return unlock || length == 0 ? 0 : EAUTH;
	}
	if (length == 0) {
		return EAUTH;           /* asked without one: not a try */
	}
	if (passcode_wait_left(&copy, passcode_seconds()) != 0) {
		return EBUSY;
	}
	passcode_make_key(passcode, length, copy.salt, copy.rounds, key);
	right = passcode_same_key(key, copy.key);
	memset_s(key, sizeof(key), 0, sizeof(key));

	lck_mtx_lock(&passcode_lock);
	keep = !right || copy.failures != 0;            /* (the count of wrong tries is in the record) */
	*changed = keep || (unlock && passcode_now.locked);
	passcode_tried(&passcode_now, right, unlock, passcode_seconds());
	copy = passcode_now;
	lck_mtx_unlock(&passcode_lock);
	if (keep) {
		(void)passcode_store(&copy);
	}
	memset_s(&copy, sizeof(copy), 0, sizeof(copy));
	return right ? 0 : EAUTH;
}

int
board_passcode_check(const void *passcode, uint32_t length, int unlock)
{
	bool changed;
	int error;

	lck_mtx_lock(&passcode_try_lock);
	error = passcode_try(passcode, length, unlock != 0, &changed);
	lck_mtx_unlock(&passcode_try_lock);
	if (changed) {
		board_passcode_changed();
	}
	return error;
}

/* passcode_try_lock held */
static int
passcode_becomes(const struct passcode *next)
{
	int error = passcode_store(next);

	if (error == 0) {
		lck_mtx_lock(&passcode_lock);
		passcode_now = *next;           /* (unlocked: whoever changes it is in) */
		lck_mtx_unlock(&passcode_lock);
	}
	return error;
}

/* passcode_try_lock held */
static void
passcode_abandon(void)
{
	memset_s(&passcode_prepared, sizeof(passcode_prepared), 0, sizeof(passcode_prepared));
	passcode_prepared_until = 0;
}

/*
 * Another one instead of old, which has to be right if there is one; no length: none any more.
 * later: only prepared. The old one stays until board_passcode_prepared(1), and stays for good without it.
 */
int
board_passcode_change(const void *old, uint32_t old_length, const void *passcode, uint32_t length, int later)
{
	struct passcode next = { .known = PASSCODE_NONE };
	bool changed = false;
	int error;

	if (!board_passcode_on()) {
		return ENOTSUP;
	}
	if (length > PASSCODE_LONGEST) {
		return EINVAL;
	}
	lck_mtx_lock(&passcode_try_lock);
	(void)passcode_copy();
	if (passcode_now.known == PASSCODE_UNREAD) {
		error = EAGAIN;                 /* nowhere to keep it yet, and there may be one */
	} else {
		error = passcode_now.known == PASSCODE_SET ? passcode_try(old, old_length, false, &changed) : 0;
	}
	if (error == 0 && length != 0) {
		next.known = PASSCODE_SET;
		next.rounds = PASSCODE_ROUNDS;
		read_random(next.salt, sizeof(next.salt));
		passcode_make_key(passcode, length, next.salt, next.rounds, next.key);
	}
	passcode_abandon();
	if (error == 0 && later) {
		passcode_prepared = next;
		passcode_prepared_until = passcode_seconds() + PASSCODE_PREPARED_SECONDS;
	} else if (error == 0) {
		error = passcode_becomes(&next);
		changed = changed || error == 0;
	}
	lck_mtx_unlock(&passcode_try_lock);
	memset_s(&next, sizeof(next), 0, sizeof(next));
	if (changed) {
		board_passcode_changed();
	}
	return error;
}

/* What was prepared last: it is the passcode from now on, or (keep 0) nothing comes of it. */
int
board_passcode_prepared(int keep)
{
	int error = 0;

	lck_mtx_lock(&passcode_try_lock);
	if (keep) {
		error = passcode_prepared_until > passcode_seconds() ? passcode_becomes(&passcode_prepared) : ENOENT;
	}
	passcode_abandon();
	lck_mtx_unlock(&passcode_try_lock);
	if (keep && error == 0) {
		board_passcode_changed();
	}
	return error;
}

/* ---- sysctls ---- */

static int
passcode_sysctl(__unused struct sysctl_oid *oid, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	uint32_t state[4];
	char text[96];

	board_passcode_state(state);
	snprintf(text, sizeof(text), "%s, %s, %u wrong, %u s to wait, %u ms a check",
	    !board_passcode_on() ? "off" : state[1] == PASSCODE_LOCK_NONE ? "none" : "set",
	    state[1] == PASSCODE_LOCK_LOCKED ? "locked" : "open", state[2], state[3], passcode_derive_ms);
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, passcode, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, passcode_sysctl, "A",
    "the screen's passcode: set or not, locked or not");

static int
passcode_forget_sysctl(__unused struct sysctl_oid *oid, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct passcode none = { .known = PASSCODE_NONE };
	int value = 0, error = SYSCTL_IN(req, &value, sizeof(value));

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (value != 1) {
		return EINVAL;
	}
	lck_mtx_lock(&passcode_try_lock);
	error = passcode_store(&none);
	if (error == 0) {
		lck_mtx_lock(&passcode_lock);
		passcode_now = none;
		lck_mtx_unlock(&passcode_lock);
	}
	lck_mtx_unlock(&passcode_try_lock);
	if (error == 0) {
		printf("passcode: forgotten, as asked\n");
		board_passcode_changed();
	}
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, passcode_forget, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, 0, 0, passcode_forget_sysctl,
    "I", "1: the screen's passcode is forgotten");
