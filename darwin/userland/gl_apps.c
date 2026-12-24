/*
 * hakios-glapps: libhakios-gles.dylib for the applications that have OpenGL ES, not for all of them.
 *
 * usage: hakios-glapps          narrows kern.exec_inject, then again after every installation (a line of rc.jobs)
 *        hakios-glapps list     says which programs it would name, and changes nothing
 *
 * inject.conf gives libhakios-gles.dylib to @installed, every program an installation put on the phone, since nobody knows
 * their names when the image is built. But dyld makes and keeps no launch data (PrebuiltLoaderSet, NAME.dyld4 in the
 * container's caches) for a program started with DYLD_INSERT_LIBRARIES, and with it goes the table of the program's Swift
 * conformances: every "is this type a P" is then a walk over all of them. Spotify's start took 25 s of processor time for
 * 18.7 (Pixel 4a, 2026-12-24), and it was killed at its end twice in such a walk. 9 of 63 programs there have OpenGL ES.
 *
 * A program has it when its executable, or a framework or library in its application's Frameworks, links OpenGLES.framework
 * or GLKit.framework (TikTok, CapCut: only a framework does). Its names then take @installed's place in the list, blanks as
 * %20. Whatever cannot be told -- a directory that does not open, a name that does not fit in the list -- leaves
 * @installed as it was: the library in a program that does not need it costs time, one missing where it is needed costs the
 * program its picture.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSByteOrder.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <notify.h>
#include <dispatch/dispatch.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define APPLICATIONS    "/private/var/containers/Bundle/Application"
#define GROUP           "/hakios/lib/libhakios-gles.dylib"
#define INSTALLED       "@installed"
#define CONF_SIZE       4096            /* the kernel's */

static char original[CONF_SIZE];        /* the list as init set it */
static char last[CONF_SIZE];            /* the one this program set last */
static uint64_t scanned;                /* the applications() of the last scan that went well */

/*
 * The last scan, kept over a restart: a scan reads the head of every program and library there is, 4 s of a processor right after
 * a start. A line "2 APPLICATIONS LIST" -- both hashes; 2 is the format, to be counted up when a scan would find something
 * else -- and the list it made.
 */
#define KEPT            "/private/var/db/hakios-glapps"
#define KEPT_FORMAT     2

/* Whether FILE is a Mach-O; if so *GL is set when it links OpenGL ES. -1: a Mach-O that cannot be read */
static int
links_gl(const char *file, bool *gl)
{
	union { uint8_t bytes[4096]; struct fat_header fat; struct mach_header_64 mh; } h;
	uint8_t *commands = NULL;
	off_t at = 0;
	int answer = 0, fd = open(file, O_RDONLY | O_CLOEXEC | O_NONBLOCK);

	if (fd < 0) {
		return errno == ENOENT ? 0 : -1;
	}
	if (pread(fd, &h, sizeof(h), 0) < (ssize_t)sizeof(struct mach_header_64)) {
		goto out;
	}
	if (h.fat.magic == OSSwapHostToBigInt32(FAT_MAGIC)) {
		const struct fat_arch *arch = (const struct fat_arch *)(h.bytes + sizeof(struct fat_header));

		for (uint32_t i = 0; i < OSSwapBigToHostInt32(h.fat.nfat_arch) && i < 16; i++) {
			if (OSSwapBigToHostInt32((uint32_t)arch[i].cputype) == CPU_TYPE_ARM64) {
				at = OSSwapBigToHostInt32(arch[i].offset);
			}
		}
		if (at == 0 || pread(fd, &h, sizeof(h), at) < (ssize_t)sizeof(struct mach_header_64)) {
			goto out;
		}
	}
	if (h.mh.magic != MH_MAGIC_64) {
		goto out;
	}
	answer = -1;
	if (h.mh.sizeofcmds > (4u << 20) || (commands = malloc(h.mh.sizeofcmds + 1)) == NULL ||
	    pread(fd, commands, h.mh.sizeofcmds, at + (off_t)sizeof(h.mh)) != (ssize_t)h.mh.sizeofcmds) {
		goto out;
	}
	answer = 1;
	commands[h.mh.sizeofcmds] = 0;
	for (uint32_t i = 0, o = 0; i < h.mh.ncmds && o + sizeof(struct load_command) <= h.mh.sizeofcmds; i++) {
		const struct load_command *lc = (const struct load_command *)(commands + o);

		if (lc->cmdsize < sizeof(*lc) || lc->cmdsize > h.mh.sizeofcmds - o) {
			answer = -1;
			break;
		}
		if ((lc->cmd == LC_LOAD_DYLIB || lc->cmd == LC_LOAD_WEAK_DYLIB || lc->cmd == LC_REEXPORT_DYLIB || lc->cmd == LC_LAZY_LOAD_DYLIB) &&
		    lc->cmdsize > sizeof(struct dylib_command)) {
			const struct dylib_command *d = (const struct dylib_command *)lc;

			if (d->dylib.name.offset < lc->cmdsize &&
			    (strstr((const char *)lc + d->dylib.name.offset, "/OpenGLES.framework/") != NULL ||
			    strstr((const char *)lc + d->dylib.name.offset, "/GLKit.framework/") != NULL)) {
				*gl = true;
			}
		}
		o += lc->cmdsize;
	}
out:
	free(commands);
	close(fd);
	return answer;
}

/* The entries of DIR whose names end in SUFFIX ("": all), each given to EACH; false if DIR is there and cannot be read */
static bool
entries(const char *dir, const char *suffix, bool (^each)(const char *path, const char *name))
{
	DIR *d = opendir(dir);
	struct dirent *e;
	bool good = true;

	if (d == NULL) {
		return errno == ENOENT || errno == ENOTDIR;
	}
	while (good && (e = readdir(d)) != NULL) {
		const size_t n = strlen(e->d_name), s = strlen(suffix);
		char path[1024];

		if (e->d_name[0] == '.' || n < s || strcmp(e->d_name + n - s, suffix) != 0) {
			continue;
		}
		if (snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int)sizeof(path)) {
			good = false;
			break;
		}
		good = each(path, e->d_name);
	}
	closedir(d);
	return good;
}

/* The programs of BUNDLE (an .app or .appex): its executables are the Mach-O files at its top. Named by NAMED when they, or
 * the application's own frameworks (SHARED), have OpenGL ES. (An extension is asked for its own links alone: they are not
 * given their application's drawing.) */
static bool
programs(const char *bundle, bool shared, bool (^named)(const char *name))
{
	return entries(bundle, "", ^bool (const char *path, const char *name) {
		struct stat st;
		bool gl = false;

		if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
			return true;
		}
		const int is = links_gl(path, &gl);

		return is < 0 ? false : is == 0 || !(gl || shared) || named(name);
	});
}

static bool
scan(bool (^named)(const char *name))
{
	return entries(APPLICATIONS, "", ^bool (const char *container, const char *uuid) {
		(void)uuid;
		return entries(container, ".app", ^bool (const char *app, const char *name) {
			__block bool shared = false;
			char dir[1024];
			(void)name;

			snprintf(dir, sizeof(dir), "%s/Frameworks", app);
			if (!entries(dir, "", ^bool (const char *path, const char *file) {
				char inside[1024];
				const char *dot = strrchr(file, '.');

				if (dot != NULL && strcmp(dot, ".framework") == 0) {
					snprintf(inside, sizeof(inside), "%s/%.*s", path, (int)(dot - file), file);
					path = inside;
				} else if (dot == NULL || strcmp(dot, ".dylib") != 0) {
					return true;
				}
				return links_gl(path, &shared) >= 0;
			})) {
				return false;
			}
			if (!programs(app, shared, named)) {
				return false;
			}
			snprintf(dir, sizeof(dir), "%s/PlugIns", app);
			return entries(dir, ".appex", ^bool (const char *appex, const char *plugin) {
				(void)plugin;
				return programs(appex, false, named);
			});
		});
	});
}

/* The list with the programs' names in @installed's place; false (and WHY) when it stays as init made it */
static bool
narrowed(char *out, size_t size, unsigned *count, const char **why)
{
	const char *group = strstr(original, GROUP " "), *end, *at;
	__block size_t n;
	__block bool fits = true;
	__block unsigned c = 0;

	*why = "no " GROUP " for " INSTALLED " in kern.exec_inject";
	if (group == NULL) {
		return false;
	}
	end = strchr(group, ';');
	at = strstr(group, INSTALLED);
	if (at == NULL || (end != NULL && at > end)) {
		return false;
	}
	n = (size_t)(at - original);
	memcpy(out, original, n);
	const size_t rest = strlen(at + strlen(INSTALLED)) + 1;
	const size_t names = n;

	*why = "an application could not be read";
	const bool read = scan(^bool (const char *name) {
		char word[256];
		size_t w = 0;

		for (const char *p = name; *p != 0; p++) {
			if (*p == ';' || *p == '%' || w + 4 > sizeof(word)) {
				return fits = false;
			}
			if (*p == ' ') {
				memcpy(word + w, "%20", 3);
				w += 3;
			} else {
				word[w++] = *p;
			}
		}
		word[w] = 0;
		/* (an application installed twice, or a program of the same name in two: once is enough) */
		out[n] = 0;
		for (const char *p = out + names; (p = strstr(p, word)) != NULL; p += w) {
			if ((p == out + names || p[-1] == ' ') && (p[w] == ' ' || p[w] == 0)) {
				return true;
			}
		}
		if (n + w + 1 + rest > size) {
			return fits = false;
		}
		if (n > names) {
			out[n++] = ' ';
		}
		memcpy(out + n, word, w);
		n += w;
		c++;
		return true;
	});
	if (!fits) {
		*why = "the names do not fit";
	}
	if (!read || !fits) {
		return false;
	}
	memcpy(out + n, at + strlen(INSTALLED), rest);
	*count = c;
	return true;
}

static uint64_t
hash_of(const char *text)
{
	uint64_t h = 0xcbf29ce484222325ull;

	for (; *text != 0; text++) {
		h = (h ^ (uint8_t)*text) * 0x100000001b3ull;
	}
	return h;
}

/* The applications there are, by their containers' names (an installation or an update makes one of its own) and theirs,
 * whatever the order. 0: not read */
static uint64_t
applications(void)
{
	__block uint64_t all = 1;

	return entries(APPLICATIONS, "", ^bool (const char *container, const char *uuid) {
		(void)uuid;
		return entries(container, ".app", ^bool (const char *app, const char *name) {
			(void)name;
			all += hash_of(app);
			return true;
		});
	}) ? all : 0;
}

/* The list of the last scan, if it was of the applications THERE and began from the same list as now */
static bool
kept(uint64_t there, char *list, size_t size)
{
	unsigned long long apps = 0, from = 0;
	int format = 0;
	bool good = false;
	FILE *f = there != 0 ? fopen(KEPT, "r") : NULL;

	if (f == NULL) {
		return false;
	}
	if (fscanf(f, "%d %llx %llx", &format, &apps, &from) == 3 && fgetc(f) == '\n' && format == KEPT_FORMAT && apps == there &&
	    from == hash_of(original) && fgets(list, (int)size, f) != NULL) {
		const size_t n = strlen(list);

		/* (its end is there: the file is whole) */
		good = n > 1 && list[n - 1] == '\n';
		list[good ? n - 1 : 0] = 0;
	}
	fclose(f);
	return good;
}

static void
keep(uint64_t there, const char *list)
{
	FILE *f = there != 0 ? fopen(KEPT ".new", "w") : NULL;

	if (f == NULL) {
		return;
	}
	const bool written = fprintf(f, "%d %llx %llx\n%s\n", KEPT_FORMAT, (unsigned long long)there,
	    (unsigned long long)hash_of(original), list) > 0;

	if (fclose(f) != 0 || !written || rename(KEPT ".new", KEPT) != 0) {
		(void)unlink(KEPT ".new");
	}
}

static void
narrow(bool only_say)
{
	const uint64_t there = applications();

	/* (LaunchServices names every application again in the first minutes after a start, and a scan is 1.4 s of a processor) */
	if (there != 0 && there == scanned && strcmp(last, original) != 0) {
		return;
	}
	static char now[CONF_SIZE];
	const char *why = NULL;
	unsigned count = 0;
	const bool known = !only_say && kept(there, now, sizeof(now));
	const bool good = known || narrowed(now, sizeof(now), &count, &why);

	if (only_say) {
		printf("%s\n", good ? now : why);
		return;
	}
	scanned = good ? there : 0;
	if (!good) {
		strlcpy(now, original, sizeof(now));
	} else if (!known) {
		keep(there, now);
	}
	if (strcmp(now, last) == 0) {
		return;
	}
	if (sysctlbyname("kern.exec_inject", NULL, NULL, now, strlen(now) + 1) != 0) {
		fprintf(stderr, "hakios-glapps: kern.exec_inject: %s\n", strerror(errno));
		return;
	}
	strlcpy(last, now, sizeof(last));
	if (known) {
		printf("hakios-glapps: the applications are those of the last scan, and so is the list\n");
	} else if (good) {
		printf("hakios-glapps: OpenGL ES in %u programs; the other applications start without a library of ours for it\n", count);
	} else {
		printf("hakios-glapps: %s: every application keeps it\n", why);
	}
	fflush(stdout);
}

int
main(int argc, char **argv)
{
	size_t size = sizeof(original) - 1;
	int token;

	if (sysctlbyname("kern.exec_inject", original, &size, NULL, 0) != 0) {
		fprintf(stderr, "hakios-glapps: no kern.exec_inject\n");
		return 1;
	}
	if (argc > 1) {
		narrow(true);
		return 0;
	}
	/*
	 * An installation: installd moves the application's directory into place and LaunchServices then says so. Until the list
	 * is made again, a moment later, a new one that has OpenGL ES would start without it, so @installed goes back in first.
	 */
	__block bool pending = false;
	const dispatch_block_t soon = ^{
		if (!pending) {
			pending = true;
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
				pending = false;
				narrow(false);
			});
		}
	};

	/* (the directory is written in without an installation too, several times in the minutes after a start) */
	const dispatch_block_t changed = ^{
		if (scanned != 0 && applications() == scanned) {
			return;
		}
		if (sysctlbyname("kern.exec_inject", NULL, NULL, original, strlen(original) + 1) == 0) {
			strlcpy(last, original, sizeof(last));
		}
		soon();
	};

	(void)notify_register_dispatch("com.apple.LaunchServices.applicationRegistered", &token, dispatch_get_main_queue(), ^(int t) {
		(void)t;
		changed();
	});
	const int fd = open(APPLICATIONS, O_EVTONLY);

	if (fd >= 0) {
		dispatch_source_t dir = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, (uintptr_t)fd, DISPATCH_VNODE_WRITE | DISPATCH_VNODE_LINK,
		    dispatch_get_main_queue());

		dispatch_source_set_event_handler(dir, changed);
		dispatch_resume(dir);
	}
	narrow(false);
	dispatch_main();
}
