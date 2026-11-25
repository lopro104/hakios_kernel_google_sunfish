/*
 * Files from the computer into the Files app's "On My iPhone", at boot: what the boot image has in /hakios/share/drop
 * (root26-darwin.sh DROP=DIR puts a directory's files there; nothing of it is in the repository) is copied into the
 * local File Provider's storage, owned by mobile, when it is not there yet with the same size.
 *
 * "On My iPhone" is the app group group.com.apple.FileProvider.LocalStorage, a container whose directory name under
 * /private/var/mobile/Containers/Shared/AppGroup is made on the phone (a UUID): found by the identifier in each one's
 * .com.apple.mobile_container_manager.metadata.plist. The container may come only once the Files app has run, so this
 * looks every 10 s for up to 30 minutes and then gives up.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SOURCE "/hakios/share/drop"
#define GROUPS "/private/var/mobile/Containers/Shared/AppGroup"
#define IDENTIFIER "group.com.apple.FileProvider.LocalStorage"
#define MOBILE 501

/* the metadata file of DIR names the local File Provider's group */
static int
is_local_storage(const char *dir)
{
	char path[1024], buf[8192];
	ssize_t n;
	int fd;

	snprintf(path, sizeof(path), "%s/.com.apple.mobile_container_manager.metadata.plist", dir);
	if ((fd = open(path, O_RDONLY)) < 0) {
		return 0;
	}
	n = read(fd, buf, sizeof(buf));
	close(fd);
	return n > 0 && memmem(buf, (size_t)n, IDENTIFIER, sizeof(IDENTIFIER) - 1) != NULL;
}

/* the storage directory of "On My iPhone" into OUT, 1; 0 when there is no such container yet */
static int
find_storage(char *out, size_t room)
{
	DIR *d = opendir(GROUPS);
	struct dirent *e;
	char dir[1024];
	int found = 0;

	if (d == NULL) {
		return 0;
	}
	while (!found && (e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.') {
			continue;
		}
		snprintf(dir, sizeof(dir), "%s/%s", GROUPS, e->d_name);
		if (is_local_storage(dir)) {
			snprintf(out, room, "%s/File Provider Storage", dir);
			found = 1;
		}
	}
	closedir(d);
	return found;
}

static int
copy(const char *from, const char *to)
{
	char buf[65536];
	ssize_t n;
	int in = open(from, O_RDONLY), out, ok = 1;

	if (in < 0) {
		return 0;
	}
	out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out < 0) {
		close(in);
		return 0;
	}
	while ((n = read(in, buf, sizeof(buf))) > 0) {
		if (write(out, buf, (size_t)n) != n) {
			ok = 0;
			break;
		}
	}
	ok = ok && n == 0 && fsync(out) == 0;
	close(in);
	close(out);
	if (ok) {
		(void)chown(to, MOBILE, MOBILE);
		(void)chmod(to, 0644);
	} else {
		unlink(to);
	}
	return ok;
}

int
main(void)
{
	char storage[1024], from[2048], to[2048];
	struct stat a, b;
	struct dirent *e;
	DIR *d;
	int copied = 0;

	if (stat(SOURCE, &a) != 0) {
		return 0;               /* (nothing to drop in this image) */
	}
	for (int tries = 0; !find_storage(storage, sizeof(storage)); tries++) {
		if (tries == 180) {
			printf("hakios-drop: no \"On My iPhone\" container after 30 minutes (open the Files app once)\n");
			return 1;
		}
		sleep(10);
	}
	if (mkdir(storage, 0755) == 0) {
		(void)chown(storage, MOBILE, MOBILE);
	}
	if ((d = opendir(SOURCE)) == NULL) {
		return 1;
	}
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.') {
			continue;
		}
		snprintf(from, sizeof(from), "%s/%s", SOURCE, e->d_name);
		snprintf(to, sizeof(to), "%s/%s", storage, e->d_name);
		if (stat(from, &a) != 0 || !S_ISREG(a.st_mode) || (stat(to, &b) == 0 && b.st_size == a.st_size)) {
			continue;
		}
		if (copy(from, to)) {
			copied++;
		} else {
			printf("hakios-drop: %s not copied: %s\n", e->d_name, strerror(errno));
		}
	}
	closedir(d);
	printf("hakios-drop: %d file(s) put into \"On My iPhone\"\n", copied);
	return 0;
}
