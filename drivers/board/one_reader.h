/*
 * Who may open a device that hears or sees (/dev/hakios-mic, /dev/hakios-camera): root, and one at a time of the system's own
 * programs (audiomxd, cameracaptured). The nodes are 0666, since those two run as "mobile": without this, whatever runs outside an
 * app's sandbox could listen or watch without a question asked. After enesuzun2002's rule (hakios-xnu-tools 885d4ccb).
 */
#ifndef HAKIOS_ONE_READER_H
#define HAKIOS_ONE_READER_H

#include <kern/locks.h>
#include <sys/codesign.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/systm.h>

static LCK_GRP_DECLARE(reader_lock_group, "hakios-reader");
static LCK_MTX_DECLARE(reader_lock, &reader_lock_group);
static int reader_pid;                  /* who has the device open, 0: no one (or root) */

static int
reader_open(const char *device)
{
	const int me = proc_selfpid();
	const char *why = NULL;
	proc_t other;
	int error = 0;

	if (suser(kauth_cred_get(), NULL) == 0) {
		return 0;
	}
	if (!csproc_get_platform_binary(current_proc())) {
		error = EPERM;
		why = "not one of the system's programs";
	} else {
		lck_mtx_lock(&reader_lock);
		if (reader_pid != 0 && reader_pid != me && (other = proc_find(reader_pid)) != NULL) {
			proc_rele(other);
			error = EBUSY;
			why = "another program has it";
		} else {
			reader_pid = me;
		}
		lck_mtx_unlock(&reader_lock);
	}
	if (error != 0) {
		printf("%s: pid %d may not open it: %s\n", device, me, why);
	}
	return error;
}

/* (the device's last close) */
static void
reader_close(void)
{
	lck_mtx_lock(&reader_lock);
	reader_pid = 0;
	lck_mtx_unlock(&reader_lock);
}

#endif /* HAKIOS_ONE_READER_H */
