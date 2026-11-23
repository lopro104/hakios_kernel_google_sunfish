/*
 * /sbin/launchd of the small image, when the kernel starts from it (rd=md0 is the small image, no
 * system image in memory): the first program the kernel runs, for a root read from the phone's
 * storage as it is needed.
 *
 * The Darwin system volume is the Android DSU image on the phone's storage, which
 * the loader serves block by block as the partition "dsu" (ufs=2; the kernel's /dev/ufs_dsu,
 * bsd/dev/board/ufs.c): only what is read comes off the storage, so the system can be as big as
 * the DSU slot (15 GiB) instead of what fits in the kernel's memory window. This program mounts that
 * volume read only on /flash, makes it the root -- this image goes to /hakios, where the system
 * volume has the directory stage0 mounts it on otherwise (init/stage0.c) -- and runs init from there,
 * as stage0 does: from then on all is as in a boot from the system image in memory.
 */
#include "mini.h"

/*
 * Boot-arg root_darwin=1: the system volume is darwin's own first container instead (/dev/ufs_darwin: iOS 27's system
 * written at darwin's block 0 by darwin/tools/darwin-write.py), and the firmware the container right after it (",c=1").
 * Without it: the DSU image, and the firmware in darwin's fourth container, as the 16.5 install left it.
 */
static int
root_darwin(void)
{
	static char args[1024];
	size_t size = sizeof(args) - 1;
	const char *p;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return 0;
	}
	for (p = args; *p != 0; p++) {         /* (libmini has no strstr) */
		if ((p == args || p[-1] == ' ') && strncmp(p, "root_darwin=1", 13) == 0 && (p[13] == 0 || p[13] == ' ')) {
			return 1;
		}
	}
	return 0;
}

int
main(int argc, char **argv, char **envp)
{
	char *init_argv[] = { "/hakios/sbin/init", NULL };
	const int flash = root_darwin();
	const char *root_dev = flash ? "/dev/ufs_darwin" : "/dev/ufs_dsu";
	const char *fw_dev = flash ? "/dev/ufs_darwin,c=1" : "/dev/ufs_darwin,c=3";
	static const char switch_to[] = "/flash hakios";
	int fd = open("/dev/console", O_RDWR, 0), tries;

	(void)argc, (void)argv;
	dup2(fd, 0);
	dup2(fd, 1);
	dup2(fd, 2);
	if (fd > 2) {
		close(fd);
	}
	printf("\n=== stage0dsu: the system volume from the phone's storage (%s) ===\n", root_dev);
	/* (the node is made before the first process runs; a few tries in case it is not there yet) */
	for (tries = 0; tries < 50; tries++) {
		if (mount("apfs", "/flash", MNT_RDONLY, (void *)root_dev) == 0) {
			break;
		}
		usleep(100000);
	}
	if (tries == 50) {
		printf("stage0dsu: cannot mount %s on /flash: %s\n", root_dev, strerror(errno));
	} else if (sysctlbyname("kern.hakios_switch_root", NULL, NULL, switch_to, sizeof(switch_to) - 1) != 0) {
		printf("stage0dsu: switching the root: %s\n", strerror(errno));
	} else {
		struct stat st;

		chdir("/");
		printf("stage0dsu: the system volume is the root, this image on /hakios\n");
		/*
		 * A phone's own firmware (modem, Wi-Fi, DSPs) where another port of it keeps it: the fourth APFS container of
		 * "darwin" (the Pixel 4a's Darwin 16.5 install, its root and two cryptexes before it), mounted read only on
		 * /hakios/fw when this image has that directory and the phone has that partition. Nothing is written.
		 */
		if (stat("/hakios/fw", &st) == 0 && stat("/dev/ufs_darwin", &st) == 0) {
			if (mount("apfs", "/hakios/fw", MNT_RDONLY, (void *)fw_dev) == 0 ||
			    /* (a DSU boot once iOS 27 is in darwin: the firmware is its second container, not the fourth) */
			    (!flash && mount("apfs", "/hakios/fw", MNT_RDONLY, (void *)(fw_dev = "/dev/ufs_darwin,c=1")) == 0)) {
				printf("stage0dsu: the firmware from %s on /hakios/fw, read only\n", fw_dev);
			} else {
				printf("stage0dsu: no firmware from %s: %s\n", fw_dev, strerror(errno));
			}
		}
		execve(init_argv[0], init_argv, envp);
		printf("stage0dsu: cannot run %s: %s\n", init_argv[0], strerror(errno));
	}
	reboot(0x08 /* RB_HALT */);
	return 1;
}
