/*
 * Tests of the APFS write path's pieces on the build machine, against images that apfsck (apfsprogs) then judges.
 *
 *   apfs-wtest commit IMAGE [N] N transactions (1) that change nothing: the checkpoint machinery alone
 *   apfs-wtest mkdirs IMAGE N   N directories (and as many empty files) made under the root, one transaction
 *   apfs-wtest files IMAGE N SEED  N files of random sizes written (some appended to, some overwritten in the middle),
 *                               every third one removed after, over several transactions; each kept file's contents
 *                               into DIR (IMAGE.expect/NAME) for the comparison with what the reader reads
 *   apfs-wtest ops IMAGE N SEED [PER]  N random operations against a model in memory (mkdir, create, write anywhere,
 *                               truncate either way, rename -- over an existing name too --, unlink, rmdir, symlink,
 *                               setxattr, removexattr, chmod), a commit every PER (10); then what the model says the
 *                               volume holds into IMAGE.census (as apfs-tool census prints it) and IMAGE.xattrs
 *   apfs-wtest ops2 IMAGE N SEED [PER]  the same against a model of inodes and names apart: hard links, renames over
 *                               and swaps, xattrs long enough for a stream of their own, copies (clonefile's),
 *                               files removed while "open" (orphans) and purged later; the contents and attributes
 *                               read back through the writer's own reading at the end, then IMAGE.census and
 *                               IMAGE.xattrs as for ops
 *   apfs-wtest spread IMAGE     blocks of every chunk freed at once: given back over as many commits as it takes
 *   apfs-wtest repack IMAGE     every B-tree node of the image taken apart and put together again
 *                               (apfs_enode_load / apfs_enode_store), its checksum made anew, written back in place:
 *                               apfsck must find the image as sound as before
 *
 * Built by tools/apfs/build-wtest.sh from the kernel's own files.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

#include "apfs_format.h"
#include "apfs_lib.h"
#include "apfs_node.h"
#include "apfs_w.h"
#include "apfs_fsw.h"

#define BS 4096

static uint32_t
rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void
seal(uint8_t *blk)
{
	uint64_t sum = apfs_fletcher64(blk + 8, BS - 8);

	memcpy(blk, &sum, 8);
}

/* The key and value sizes of a fixed-size tree, by its subtype; 0 for a tree of variable sizes */
static void
fixed_sizes(uint32_t subtype, uint32_t *ks, uint32_t *vs)
{
	*ks = *vs = 0;
	switch (subtype) {
	case APFS_OBJECT_TYPE_OMAP:
		*ks = 16;
		*vs = 16;
		break;
	case APFS_OBJECT_TYPE_SPACEMAN_FREE_QUEUE:
		*ks = 16;
		*vs = 8;
		break;
	}
}

static int
cmd_repack(const char *path)
{
	int fd = open(path, O_RDWR);
	uint8_t blk[BS], again[BS], data[BS], data2[BS];
	uint64_t nodes = 0, changed = 0, failed = 0;
	off_t size;

	if (fd < 0) {
		perror(path);
		return 1;
	}
	size = lseek(fd, 0, SEEK_END);
	for (off_t at = 0; at + BS <= size; at += BS) {
		struct apfs_enode n, m;
		uint32_t type, subtype, ks, vs;

		if (pread(fd, blk, BS, at) != BS) {
			perror("read");
			return 1;
		}
		if (!apfs_checksum_ok(blk, BS)) {
			continue;
		}
		type = rd32(blk + 24) & APFS_OBJECT_TYPE_MASK;
		subtype = rd32(blk + 28);
		if (type != APFS_OBJECT_TYPE_BTREE && type != APFS_OBJECT_TYPE_BTREE_NODE) {
			continue;
		}
		fixed_sizes(subtype, &ks, &vs);
		if (apfs_enode_load(&n, data, blk, BS, ks, vs) != 0) {
			printf("block %lld: does not load\n", (long long)(at / BS));
			failed++;
			continue;
		}
		nodes++;
		memcpy(again, blk, BS);
		if (apfs_enode_store(&n, again) != 0) {
			printf("block %lld: does not store\n", (long long)(at / BS));
			failed++;
			continue;
		}
		seal(again);
		/* what was stored loads back as the same records */
		if (apfs_enode_load(&m, data2, again, BS, ks, vs) != 0 || m.nrec != n.nrec) {
			printf("block %lld: stored, does not load back the same\n", (long long)(at / BS));
			failed++;
			continue;
		}
		for (uint32_t i = 0; i < n.nrec; i++) {
			if (m.rec[i].klen != n.rec[i].klen || m.rec[i].vlen != n.rec[i].vlen || m.rec[i].ghost != n.rec[i].ghost ||
			    memcmp(apfs_enode_key(&m, i), apfs_enode_key(&n, i), n.rec[i].klen) != 0 ||
			    memcmp(apfs_enode_val(&m, i), apfs_enode_val(&n, i), n.rec[i].vlen) != 0) {
				printf("block %lld: record %u differs after a round trip\n", (long long)(at / BS), i);
				failed++;
				break;
			}
		}
		if (memcmp(again, blk, BS) != 0) {
			changed++;
			if (pwrite(fd, again, BS, at) != BS) {
				perror("write");
				return 1;
			}
		}
	}
	close(fd);
	printf("repack: %llu nodes, %llu written back changed, %llu failed\n", (unsigned long long)nodes,
	    (unsigned long long)changed, (unsigned long long)failed);
	return failed != 0;
}

static int fd_dev;

static int
dev_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	(void)ctx;
	return pread(fd_dev, buf, len, (off_t)off) == (ssize_t)len ? 0 : EIO;
}

static int
dev_write(void *ctx, uint64_t off, const void *buf, size_t len)
{
	(void)ctx;
	return pwrite(fd_dev, buf, len, (off_t)off) == (ssize_t)len ? 0 : EIO;
}

static int
open_w(const char *path, struct apfs_w *w)
{
	struct apfs_dev dev = { .ctx = NULL, .read = dev_read, .write = dev_write };
	int err;

	if ((fd_dev = open(path, O_RDWR)) < 0) {
		perror(path);
		return 1;
	}
	dev.size = (uint64_t)lseek(fd_dev, 0, SEEK_END);
	if ((err = apfs_w_open(w, &dev)) != 0) {
		fprintf(stderr, "apfs_w_open: %d (%s)\n", err, w->why ? w->why : "");
		return 1;
	}
	return 0;
}

static int
cmd_commit(const char *path, int n)
{
	static struct apfs_w w;
	int err;

	if (open_w(path, &w) != 0) {
		return 1;
	}
	for (int i = 0; i < n; i++) {
		if ((err = apfs_w_commit(&w)) != 0) {
			fprintf(stderr, "commit %d: %d (%s)\n", i, err, w.why ? w.why : "");
			return 1;
		}
	}
	printf("commit: %d transactions, the next xid %llu\n", n, (unsigned long long)w.xid);
	apfs_w_close(&w);
	close(fd_dev);
	return 0;
}

static int
cmd_mkdirs(const char *path, int n, int per_txn)
{
	static struct apfs_w w;
	static struct apfs_wvol v;
	int err;

	if (open_w(path, &w) != 0) {
		return 1;
	}
	for (int i = 0; i < n;) {
		if ((err = apfs_wvol_open(&w, 0, &v)) != 0) {
			fprintf(stderr, "apfs_wvol_open: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		v.now = 1764400000ull * 1000000000ull + (uint64_t)i;
		for (int k = 0; k < per_txn && i < n; k++, i++) {
			char name[64];
			uint64_t id;

			snprintf(name, sizeof(name), "dir-%05d", i);
			if ((err = apfs_fs_mkdir(&v, APFS_ROOT_DIR_INO_NUM, name, 0755, &id)) != 0) {
				fprintf(stderr, "mkdir %s: %d (%s)\n", name, err, w.why ? w.why : "");
				return 1;
			}
			snprintf(name, sizeof(name), "file-%05d", i);
			if ((err = apfs_fs_create(&v, APFS_ROOT_DIR_INO_NUM, name, 0644, &id)) != 0) {
				fprintf(stderr, "create %s: %d (%s)\n", name, err, w.why ? w.why : "");
				return 1;
			}
		}
		if ((err = apfs_wvol_flush(&v)) != 0 || (err = apfs_w_commit(&w)) != 0) {
			fprintf(stderr, "flush/commit: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		apfs_wvol_close(&v);
	}
	printf("mkdirs: %d directories and files, the next xid %llu\n", n, (unsigned long long)w.xid);
	apfs_w_close(&w);
	close(fd_dev);
	return 0;
}

static uint32_t rng;

static uint32_t
rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return rng;
}

static int
cmd_files(const char *path, int n, uint32_t seed)
{
	static struct apfs_w w;
	static struct apfs_wvol v;
	char dir[1024];
	int err;

	rng = seed ? seed : 1;
	snprintf(dir, sizeof(dir), "%s.expect", path);
	mkdir(dir, 0755);
	if (open_w(path, &w) != 0) {
		return 1;
	}
	for (int i = 0; i < n;) {
		if ((err = apfs_wvol_open(&w, 0, &v)) != 0) {
			fprintf(stderr, "apfs_wvol_open: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		v.now = 1764400000ull * 1000000000ull + (uint64_t)i;
		for (int k = 0; k < 10 && i < n; k++, i++) {
			char name[64], ep[1200];
			uint64_t id, size = rnd() % 200000, at = 0;
			uint8_t *data = calloc(1, size + 1);
			FILE *f;

			for (uint64_t b = 0; b < size; b++) {
				data[b] = (uint8_t)(rnd() >> 7);
			}
			snprintf(name, sizeof(name), "f%05d", i);
			if ((err = apfs_fs_create(&v, APFS_ROOT_DIR_INO_NUM, name, 0644, &id)) != 0) {
				fprintf(stderr, "create %s: %d (%s)\n", name, err, w.why ? w.why : "");
				return 1;
			}
			/* in pieces of random lengths */
			while (at < size) {
				uint64_t piece = 1 + rnd() % 70000;

				piece = piece > size - at ? size - at : piece;
				if ((err = apfs_fs_write(&v, id, at, data + at, piece)) != 0) {
					fprintf(stderr, "write %s: %d (%s)\n", name, err, w.why ? w.why : "");
					return 1;
				}
				at += piece;
			}
			/* and a stretch in the middle written again */
			if (size > 100) {
				uint64_t o = rnd() % (size - 50), l = 1 + rnd() % 50;

				for (uint64_t b = o; b < o + l; b++) {
					data[b] ^= 0x5a;
				}
				if ((err = apfs_fs_write(&v, id, o, data + o, l)) != 0) {
					fprintf(stderr, "rewrite %s: %d\n", name, err);
					return 1;
				}
			}
			snprintf(ep, sizeof(ep), "%s/%s", dir, name);
			if ((f = fopen(ep, "wb")) != NULL) {
				fwrite(data, 1, size, f);
				fclose(f);
			}
			free(data);
			if (i % 3 == 2) {
				/* one made before in this transaction or an earlier one: removed */
				snprintf(name, sizeof(name), "f%05d", i - 1);
				if ((err = apfs_fs_unlink(&v, APFS_ROOT_DIR_INO_NUM, name)) != 0) {
					fprintf(stderr, "unlink %s: %d (%s)\n", name, err, w.why ? w.why : "");
					return 1;
				}
				snprintf(ep, sizeof(ep), "%s/%s", dir, name);
				unlink(ep);
			}
		}
		if ((err = apfs_wvol_flush(&v)) != 0 || (err = apfs_w_commit(&w)) != 0) {
			fprintf(stderr, "flush/commit: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		apfs_wvol_close(&v);
	}
	printf("files: %d written, the next xid %llu\n", n, (unsigned long long)w.xid);
	apfs_w_close(&w);
	close(fd_dev);
	return 0;
}

/* ---- the model ---- */

#define M_MAX 400
#define M_XA  4

struct mnode {
	bool     used;
	int      parent;
	char     name[48];
	int      type;                  /* APFS_DT_DIR, _REG, _LNK */
	uint64_t id;
	uint8_t *data;
	uint64_t size;
	uint16_t mode;
	char     target[96];
	int      nxa;
	char     xname[M_XA][24];
	uint32_t xlen[M_XA];
	uint8_t  xdata[M_XA][300];
	int      children;
};

static struct mnode M[M_MAX];
static int name_counter;

static int
m_new(void)
{
	for (int i = 1; i < M_MAX; i++) {
		if (!M[i].used) {
			memset(&M[i], 0, sizeof(M[i]));
			return i;
		}
	}
	return -1;
}

static int
m_pick(int type)
{
	int tries = 0;

	while (tries++ < 2000) {
		int i = (int)(rnd() % M_MAX);

		if (i == 0 ? type == APFS_DT_DIR : (M[i].used && (type == 0 || M[i].type == type))) {
			return i;
		}
	}
	return type == APFS_DT_DIR ? 0 : -1;
}

static bool
m_under(int node, int dir)
{
	for (int d = dir; d > 0; d = M[d].parent) {
		if (d == node) {
			return true;
		}
	}
	return false;
}

static void
m_path(int i, char *out, size_t room)
{
	if (i == 0) {
		out[0] = 0;
		return;
	}
	m_path(M[i].parent, out, room);
	strncat(out, "/", room - strlen(out) - 1);
	strncat(out, M[i].name, room - strlen(out) - 1);
}

static uint64_t
m_id(int i)
{
	return i == 0 ? APFS_ROOT_DIR_INO_NUM : M[i].id;
}

static void
m_drop(int i)
{
	free(M[i].data);
	M[i].used = false;
	M[i].data = NULL;
}

#define CHECK(call) do { int e_ = (call); if (e_ != 0) { fprintf(stderr, "op %d: %s: %d (%s)\n", op, #call, e_, w.why ? w.why : ""); return 1; } } while (0)

static int
cmd_ops(const char *path, int n, uint32_t seed, int per)
{
	static struct apfs_w w;
	static struct apfs_wvol v;
	int err, op = 0;
	char p1[1024];

	rng = seed ? seed : 1;
	memset(M, 0, sizeof(M));
	M[0].used = true;
	M[0].type = APFS_DT_DIR;
	if (open_w(path, &w) != 0) {
		return 1;
	}
	while (op < n) {
		if ((err = apfs_wvol_open(&w, 0, &v)) != 0) {
			fprintf(stderr, "apfs_wvol_open: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		for (int k = 0; k < per && op < n && !apfs_w_queues_full(&w); k++, op++) {
			uint32_t what = rnd() % 100;

			v.now = 1764400000ull * 1000000000ull + (uint64_t)op * 1000;
			if (what < 12) {                                        /* mkdir */
				int d = m_pick(APFS_DT_DIR), i = m_new();

				if (i < 0) {
					continue;
				}
				snprintf(M[i].name, sizeof(M[i].name), "d%04d", name_counter++);
				CHECK(apfs_fs_mkdir(&v, m_id(d), M[i].name, 0755, &M[i].id));
				M[i].used = true;
				M[i].parent = d;
				M[i].type = APFS_DT_DIR;
				M[i].mode = 040755;
				M[d].children++;
			} else if (what < 30) {                                 /* create (and write) */
				int d = m_pick(APFS_DT_DIR), i = m_new();
				uint64_t size = rnd() % 3 == 0 ? 0 : rnd() % 90000;

				if (i < 0) {
					continue;
				}
				snprintf(M[i].name, sizeof(M[i].name), "f%04d", name_counter++);
				CHECK(apfs_fs_create(&v, m_id(d), M[i].name, 0644, &M[i].id));
				M[i].used = true;
				M[i].parent = d;
				M[i].type = APFS_DT_REG;
				M[i].mode = 0100644;
				M[d].children++;
				M[i].data = calloc(1, size + 1);
				M[i].size = size;
				for (uint64_t b = 0; b < size; b++) {
					M[i].data[b] = (uint8_t)(rnd() >> 9);
				}
				if (size != 0) {
					CHECK(apfs_fs_write(&v, M[i].id, 0, M[i].data, size));
				}
			} else if (what < 45) {                                 /* write somewhere */
				int i = m_pick(APFS_DT_REG);
				uint64_t at, len, end;

				if (i < 0) {
					continue;
				}
				at = rnd() % (M[i].size + 20000);
				len = 1 + rnd() % 30000;
				end = at + len;
				if (end > M[i].size) {
					M[i].data = realloc(M[i].data, end + 1);
					memset(M[i].data + M[i].size, 0, end - M[i].size);
					M[i].size = end;
				}
				for (uint64_t b = at; b < end; b++) {
					M[i].data[b] = (uint8_t)(rnd() >> 11);
				}
				CHECK(apfs_fs_write(&v, M[i].id, at, M[i].data + at, len));
			} else if (what < 53) {                                 /* truncate */
				int i = m_pick(APFS_DT_REG);
				uint64_t size;

				if (i < 0) {
					continue;
				}
				size = rnd() % 2 ? rnd() % (M[i].size + 1) : M[i].size + rnd() % 20000;
				M[i].data = realloc(M[i].data, size + 1);
				if (size > M[i].size) {
					memset(M[i].data + M[i].size, 0, size - M[i].size);
				}
				M[i].size = size;
				CHECK(apfs_fs_truncate(&v, M[i].id, size));
			} else if (what < 63) {                                 /* rename */
				int i = m_pick(0), d = m_pick(APFS_DT_DIR), t;
				char name[48];

				if (i < 0 || (M[i].type == APFS_DT_DIR && m_under(i, d))) {
					continue;
				}
				t = -1;
				if (rnd() % 3 == 0) {
					/* over an existing name in D: a file over a file, an empty directory over an empty one */
					for (int j = 1; j < M_MAX; j++) {
						if (M[j].used && M[j].parent == d && j != i && (M[j].type == APFS_DT_DIR) == (M[i].type == APFS_DT_DIR) &&
						    (M[j].type != APFS_DT_DIR || M[j].children == 0) && !m_under(j, d)) {
							t = j;
							break;
						}
					}
				}
				if (t >= 0) {
					strcpy(name, M[t].name);
				} else {
					snprintf(name, sizeof(name), "r%04d", name_counter++);
				}
				{
					uint64_t orph;

					CHECK(apfs_fs_rename(&v, m_id(M[i].parent), M[i].name, strlen(M[i].name), m_id(d), name, strlen(name), 0,
					    false, &orph));
				}
				if (t >= 0) {
					M[M[t].parent].children--;
					m_drop(t);
				}
				M[M[i].parent].children--;
				M[d].children++;
				M[i].parent = d;
				strcpy(M[i].name, name);
			} else if (what < 73) {                                 /* unlink a file or link, or an empty directory */
				int i = m_pick(0);

				if (i < 0 || (M[i].type == APFS_DT_DIR && M[i].children != 0)) {
					continue;
				}
				CHECK(apfs_fs_unlink(&v, m_id(M[i].parent), M[i].name));
				M[M[i].parent].children--;
				m_drop(i);
			} else if (what < 80) {                                 /* symlink */
				int d = m_pick(APFS_DT_DIR), i = m_new();

				if (i < 0) {
					continue;
				}
				snprintf(M[i].name, sizeof(M[i].name), "l%04d", name_counter++);
				snprintf(M[i].target, sizeof(M[i].target), "../target/%u", rnd() % 100000);
				CHECK(apfs_fs_symlink(&v, m_id(d), M[i].name, M[i].target, &M[i].id));
				M[i].used = true;
				M[i].parent = d;
				M[i].type = APFS_DT_LNK;
				M[i].mode = 0120755;
				M[d].children++;
			} else if (what < 92) {                                 /* setxattr */
				int i = m_pick(0), x;
				char name[24];

				if (i <= 0 || M[i].type == APFS_DT_LNK) {
					continue;
				}
				snprintf(name, sizeof(name), "user.x%u", rnd() % 6);
				for (x = 0; x < M[i].nxa && strcmp(M[i].xname[x], name) != 0; x++) {
				}
				if (x == M[i].nxa) {
					if (M[i].nxa == M_XA) {
						continue;
					}
					M[i].nxa++;
				}
				strcpy(M[i].xname[x], name);
				M[i].xlen[x] = rnd() % 300;
				for (uint32_t b = 0; b < M[i].xlen[x]; b++) {
					M[i].xdata[x][b] = (uint8_t)rnd();
				}
				CHECK(apfs_fs_setxattr(&v, M[i].id, name, M[i].xdata[x], M[i].xlen[x], 0));
			} else if (what < 96) {                                 /* removexattr */
				int i = m_pick(0);

				if (i <= 0 || M[i].nxa == 0) {
					continue;
				}
				CHECK(apfs_fs_removexattr(&v, M[i].id, M[i].xname[M[i].nxa - 1]));
				M[i].nxa--;
			} else {                                                /* chmod */
				int i = m_pick(0);
				struct apfs_fs_attr a;

				if (i <= 0 || M[i].type == APFS_DT_LNK) {
					continue;
				}
				memset(&a, 0, sizeof(a));
				a.mode = (uint16_t)(rnd() % 0777);
				CHECK(apfs_fs_setattr(&v, M[i].id, APFS_SET_MODE, &a));
				M[i].mode = (uint16_t)((M[i].mode & 0170000) | a.mode);
			}
		}
		if ((err = apfs_wvol_flush(&v)) != 0 || (err = apfs_w_commit(&w)) != 0) {
			fprintf(stderr, "flush/commit: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		apfs_wvol_close(&v);
	}
	apfs_w_close(&w);
	close(fd_dev);
	/* what the model says is there */
	{
		char cp[1100], xp[1100];
		FILE *c, *x;

		snprintf(cp, sizeof(cp), "%s.census", path);
		snprintf(xp, sizeof(xp), "%s.xattrs", path);
		c = fopen(cp, "w");
		x = fopen(xp, "w");
		for (int i = 1; i < M_MAX; i++) {
			uint64_t h = 0xcbf29ce484222325ULL;

			if (!M[i].used) {
				continue;
			}
			p1[0] = 0;
			m_path(i, p1, sizeof(p1));
			if (M[i].type == APFS_DT_REG) {
				for (uint64_t b = 0; b < M[i].size; b++) {
					h ^= M[i].data[b];
					h *= 0x100000001b3ULL;
				}
				fprintf(c, "%s\t8\t%06o\t%llu\t%016llx\n", p1, M[i].mode, (unsigned long long)M[i].size, (unsigned long long)h);
			} else if (M[i].type == APFS_DT_DIR) {
				fprintf(c, "%s\t4\t%06o\n", p1, M[i].mode);
			} else {
				fprintf(c, "%s\t10\t%s\n", p1, M[i].target);
			}
			for (int k = 0; k < M[i].nxa; k++) {
				fprintf(x, "%s\t%s\t%u\n", p1, M[i].xname[k], M[i].xlen[k]);
			}
		}
		fclose(c);
		fclose(x);
	}
	printf("ops: %d done\n", n);
	return 0;
}

/* ---- ops2: inodes and names ---- */

#define I_MAX 300
#define N_MAX 500
#define X_MAX 4

struct minode {
	bool     used;
	uint64_t id;
	int      type;          /* APFS_DT_* */
	uint16_t mode;
	uint8_t *data;
	uint64_t size;
	char     target[96];
	int      nx;
	char     xname[X_MAX][32];
	uint32_t xlen[X_MAX];
	uint8_t *xdata[X_MAX];
	int      nlink;         /* names */
	int      children;      /* a directory's */
	bool     orphan;        /* no name, kept: to be purged */
};

struct mname {
	bool used;
	int  parent;            /* an inode (a directory) */
	int  ino;
	char name[40];
};

static struct minode I2[I_MAX];
static struct mname N2[N_MAX];

static int
i2_new(void)
{
	for (int i = 1; i < I_MAX; i++) {
		if (!I2[i].used) {
			memset(&I2[i], 0, sizeof(I2[i]));
			I2[i].used = true;
			return i;
		}
	}
	return -1;
}

static int
n2_new(void)
{
	for (int i = 0; i < N_MAX; i++) {
		if (!N2[i].used) {
			memset(&N2[i], 0, sizeof(N2[i]));
			N2[i].used = true;
			return i;
		}
	}
	return -1;
}

static int
n2_pick(int type)
{
	for (int t = 0; t < 3000; t++) {
		int n = (int)(rnd() % N_MAX);

		if (N2[n].used && (type == 0 || I2[N2[n].ino].type == type)) {
			return n;
		}
	}
	return -1;
}

static int
dir_pick(void)
{
	int n = rnd() % 4 == 0 ? -1 : n2_pick(APFS_DT_DIR);

	return n < 0 ? 0 : N2[n].ino;
}

static int
name_of_dir(int dino)
{
	for (int n = 0; n < N_MAX; n++) {
		if (N2[n].used && N2[n].ino == dino) {
			return n;
		}
	}
	return -1;
}

/* is directory inode A at or above directory inode B? */
static bool
dir_above(int a, int b)
{
	for (int d = b, guard = 0; guard < 100; guard++) {
		int n;

		if (d == a) {
			return true;
		}
		if (d == 0) {
			return false;
		}
		n = name_of_dir(d);
		if (n < 0) {
			return false;
		}
		d = N2[n].parent;
	}
	return true;
}

static void
dir_path(int dino, char *out, size_t room)
{
	int n;

	if (dino == 0) {
		out[0] = 0;
		return;
	}
	n = name_of_dir(dino);
	dir_path(N2[n].parent, out, room);
	strncat(out, "/", room - strlen(out) - 1);
	strncat(out, N2[n].name, room - strlen(out) - 1);
}

static uint64_t
i2_id(int i)
{
	return i == 0 ? APFS_ROOT_DIR_INO_NUM : I2[i].id;
}

static int
model_seek(struct apfs_wvol *v, uint64_t id, uint64_t size, uint64_t off, bool hole, uint64_t *out)
{
	if (off > size) {
		return ENXIO;
	}
	if (off == size) {
		if (hole) {
			*out = size;
			return 0;
		}
		return ENXIO;
	}
	while (off < size) {
		uint64_t p, run;
		int err = apfs_fs_map(v, id, off / BS, 1, false, &p, &run);

		if (err != 0) {
			return err;
		}
		if ((p == 0) == hole) {
			*out = off;
			return 0;
		}
		off = MIN(size, (off / BS + 1) * BS);
	}
	if (hole) {
		*out = size;
		return 0;
	}
	return ENXIO;
}

static void
i2_drop(int i)
{
	free(I2[i].data);
	for (int x = 0; x < I2[i].nx; x++) {
		free(I2[i].xdata[x]);
	}
	memset(&I2[i], 0, sizeof(I2[i]));
}

static int
n2_find(int parent, const char *name)
{
	for (int n = 0; n < N_MAX; n++) {
		if (N2[n].used && N2[n].parent == parent && strcmp(N2[n].name, name) == 0) {
			return n;
		}
	}
	return -1;
}

/* a name gone from the model: its inode's count, and the inode with it if that was the last (unless kept) */
static void
n2_remove(int n, bool keep)
{
	int i = N2[n].ino;

	I2[N2[n].parent].children--;
	N2[n].used = false;
	if (I2[i].type == APFS_DT_DIR) {
		i2_drop(i);
		return;
	}
	if (--I2[i].nlink == 0) {
		if (keep) {
			I2[i].orphan = true;
		} else {
			i2_drop(i);
		}
	}
}

#define TR(...) do { if (getenv("APFS_WTEST_TRACE")) { printf("op %d: ", op); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int
cmd_ops2(const char *path, int n, uint32_t seed, int per)
{
	static struct apfs_w w;
	static struct apfs_wvol v;
	int err, op = 0, counter = 0;

	rng = seed ? seed : 1;
	memset(I2, 0, sizeof(I2));
	memset(N2, 0, sizeof(N2));
	I2[0].used = true;
	I2[0].type = APFS_DT_DIR;
	if (open_w(path, &w) != 0) {
		return 1;
	}
	apfs_w_set_deferred(&w, getenv("APFS_WTEST_DEFER") != NULL);
	while (op < n) {
		if ((err = apfs_wvol_open(&w, 0, &v)) != 0) {
			fprintf(stderr, "apfs_wvol_open: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		for (int k = 0; k < per && op < n && !apfs_w_queues_full(&w); k++, op++) {
			uint32_t what = rnd() % 100;
			char name[40];

			v.now = 1764400000ull * 1000000000ull + (uint64_t)op * 1000;
			snprintf(name, sizeof(name), "n%05d", counter++);
			if (what < 10) {                                        /* mkdir */
				int d = dir_pick(), i = i2_new(), nm = n2_new();

				if (i < 0 || nm < 0) {
					if (i >= 0) {
						I2[i].used = false;
					}
					if (nm >= 0) {
						N2[nm].used = false;
					}
					continue;
				}
				CHECK(apfs_fs_mkdir(&v, i2_id(d), name, 0755, &I2[i].id));
				TR("mkdir %s in %d -> inode %d", name, d, i);
				I2[i].type = APFS_DT_DIR;
				I2[i].mode = 040755;
				N2[nm] = (struct mname){ true, d, i, "" };
				strcpy(N2[nm].name, name);
				I2[d].children++;
			} else if (what < 25) {                                 /* create, write */
				int d = dir_pick(), i = i2_new(), nm = n2_new();
				uint64_t size = rnd() % 3 == 0 ? 0 : rnd() % 70000;

				if (i < 0 || nm < 0) {
					if (i >= 0) {
						I2[i].used = false;
					}
					if (nm >= 0) {
						N2[nm].used = false;
					}
					continue;
				}
				CHECK(apfs_fs_create(&v, i2_id(d), name, 0644, &I2[i].id));
				TR("create %s in %d -> inode %d", name, d, i);
				I2[i].type = APFS_DT_REG;
				I2[i].mode = 0100644;
				I2[i].nlink = 1;
				I2[i].data = calloc(1, size + 1);
				I2[i].size = size;
				for (uint64_t b = 0; b < size; b++) {
					I2[i].data[b] = (uint8_t)(rnd() >> 9);
				}
				if (size != 0) {
					/* in pieces, in no order, some past a hole */
					uint64_t at = size;

					while (at > 0) {
						uint64_t piece = 1 + rnd() % 20000, from;

						piece = MIN(piece, at);
						from = at - piece;
						CHECK(apfs_fs_write(&v, I2[i].id, from, I2[i].data + from, piece));
						at = from;
					}
				}
				N2[nm] = (struct mname){ true, d, i, "" };
				strcpy(N2[nm].name, name);
				I2[d].children++;
			} else if (what < 35) {                                 /* write somewhere, or truncate */
				int nm = n2_pick(APFS_DT_REG), i;
				uint64_t at, len, end;

				if (nm < 0) {
					continue;
				}
				i = N2[nm].ino;
				if (rnd() % 3 == 0) {
					uint64_t size = rnd() % 2 ? rnd() % (I2[i].size + 1) : I2[i].size + rnd() % 60000;

					I2[i].data = realloc(I2[i].data, size + 1);
					if (size > I2[i].size) {
						memset(I2[i].data + I2[i].size, 0, size - I2[i].size);
					}
					I2[i].size = size;
					CHECK(apfs_fs_truncate(&v, I2[i].id, size));
					continue;
				}
				at = rnd() % (I2[i].size + 30000);
				len = 1 + rnd() % 20000;
				end = at + len;
				if (end > I2[i].size) {
					I2[i].data = realloc(I2[i].data, end + 1);
					memset(I2[i].data + I2[i].size, 0, end - I2[i].size);
					I2[i].size = end;
				}
				for (uint64_t b = at; b < end; b++) {
					I2[i].data[b] = (uint8_t)(rnd() >> 11);
				}
				CHECK(apfs_fs_write(&v, I2[i].id, at, I2[i].data + at, len));
			} else if (what < 43) {                                 /* link */
				int nm = n2_pick(0), d = dir_pick(), nn = n2_new(), i;

				if (nm < 0 || nn < 0 || I2[N2[nm].ino].type == APFS_DT_DIR) {
					if (nn >= 0) {
						N2[nn].used = false;
					}
					continue;
				}
				i = N2[nm].ino;
				TR("link inode %d (%s) as %s in %d", i, N2[nm].name, name, d);
				CHECK(apfs_fs_link(&v, I2[i].id, i2_id(d), name, strlen(name)));
				N2[nn] = (struct mname){ true, d, i, "" };
				strcpy(N2[nn].name, name);
				I2[i].nlink++;
				I2[d].children++;
			} else if (what < 53) {                                 /* rename, over a name, or a swap */
				int nm = n2_pick(0), d = dir_pick(), t = -1, i;
				bool swap = rnd() % 4 == 0;
				uint64_t orph = 0;

				if (nm < 0) {
					continue;
				}
				i = N2[nm].ino;
				if (I2[i].type == APFS_DT_DIR && dir_above(i, d)) {
					continue;
				}
				if (swap || rnd() % 3 == 0) {
					for (int c = 0; c < N_MAX; c++) {
						if (N2[c].used && N2[c].parent == d && c != nm &&
						    (swap || ((I2[N2[c].ino].type == APFS_DT_DIR) == (I2[i].type == APFS_DT_DIR) &&
						    (I2[N2[c].ino].type != APFS_DT_DIR || I2[N2[c].ino].children == 0))) &&
						    !(I2[N2[c].ino].type == APFS_DT_DIR && dir_above(N2[c].ino, N2[nm].parent)) &&
						    !(swap && I2[i].type == APFS_DT_DIR && dir_above(i, d))) {
							t = c;
							break;
						}
					}
					if (swap && t < 0) {
						continue;
					}
				}
				if (swap) {
					TR("swap %s in %d with %s in %d", N2[nm].name, N2[nm].parent, N2[t].name, d);
					CHECK(apfs_fs_rename(&v, i2_id(N2[nm].parent), N2[nm].name, strlen(N2[nm].name), i2_id(d), N2[t].name,
					    strlen(N2[t].name), APFS_RENAME_SWAP, false, &orph));
					{
						int a = N2[nm].ino;

						N2[nm].ino = N2[t].ino;
						N2[t].ino = a;
					}
					continue;
				}
				{
					bool keep = rnd() % 2 == 0;
					const char *to = t >= 0 ? N2[t].name : name;

					TR("rename %s in %d (inode %d) to %s in %d%s", N2[nm].name, N2[nm].parent, i, to, d, t >= 0 ? " over" : "");

					CHECK(apfs_fs_rename(&v, i2_id(N2[nm].parent), N2[nm].name, strlen(N2[nm].name), i2_id(d), to,
					    strlen(to), 0, keep, &orph));
					if (t >= 0) {
						if (N2[t].ino == i) {
							continue;       /* (two names of one file) */
						}
						strcpy(name, N2[t].name);
						n2_remove(t, keep);
					}
					I2[N2[nm].parent].children--;
					I2[d].children++;
					N2[nm].parent = d;
					strcpy(N2[nm].name, name);
				}
			} else if (what < 63) {                                 /* remove a name (sometimes kept: an orphan) */
				int nm = n2_pick(0), i;
				bool keep = rnd() % 3 == 0, orphaned;

				if (nm < 0) {
					continue;
				}
				i = N2[nm].ino;
				if (I2[i].type == APFS_DT_DIR && I2[i].children != 0) {
					continue;
				}
				TR("remove %s in %d (inode %d, %d links)%s", N2[nm].name, N2[nm].parent, i, I2[i].nlink, keep ? " keep" : "");
				CHECK(apfs_fs_remove(&v, i2_id(N2[nm].parent), N2[nm].name, strlen(N2[nm].name), keep, &orphaned));
				if (orphaned != (keep && I2[i].type != APFS_DT_DIR && I2[i].nlink == 1)) {
					fprintf(stderr, "op %d: remove says orphaned %d\n", op, orphaned);
					return 1;
				}
				n2_remove(nm, keep);
			} else if (what < 67) {                                 /* purge an orphan */
				for (int i = 1; i < I_MAX && getenv("APFS_WTEST_NO_PURGE") == NULL; i++) {
					if (I2[i].used && I2[i].orphan) {
						CHECK(apfs_fs_purge(&v, I2[i].id));
						i2_drop(i);
						break;
					}
				}
			} else if (what < 72) {                                 /* symlink */
				int d = dir_pick(), i = i2_new(), nm = n2_new();

				if (i < 0 || nm < 0) {
					if (i >= 0) {
						I2[i].used = false;
					}
					if (nm >= 0) {
						N2[nm].used = false;
					}
					continue;
				}
				snprintf(I2[i].target, sizeof(I2[i].target), "../t/%u", rnd() % 100000);
				CHECK(apfs_fs_symlink(&v, i2_id(d), name, I2[i].target, &I2[i].id));
				I2[i].type = APFS_DT_LNK;
				I2[i].mode = 0120755;
				I2[i].nlink = 1;
				N2[nm] = (struct mname){ true, d, i, "" };
				strcpy(N2[nm].name, name);
				I2[d].children++;
			} else if (what < 84) {                                 /* setxattr: short, or long (a stream) */
				int nm = n2_pick(0), i, x;
				char xn[32];

				if (nm < 0 || I2[N2[nm].ino].type == APFS_DT_LNK) {
					continue;
				}
				i = N2[nm].ino;
				{
					static const char *const special[] = { "com.apple.ResourceFork", "com.apple.system.Security",
						                               "com.apple.FinderInfo" };
					uint32_t r = rnd() % 9;

					if (r < 3) {
						snprintf(xn, sizeof(xn), "%s", special[r]);
					} else {
						snprintf(xn, sizeof(xn), "user.x%u", r);
					}
				}
				for (x = 0; x < I2[i].nx && strcmp(I2[i].xname[x], xn) != 0; x++) {
				}
				if (x == I2[i].nx) {
					if (x == X_MAX) {
						continue;
					}
					I2[i].nx++;
					I2[i].xdata[x] = NULL;
				}
				strcpy(I2[i].xname[x], xn);
				free(I2[i].xdata[x]);
				I2[i].xlen[x] = strcmp(xn, "com.apple.FinderInfo") == 0 ? 32 : rnd() % 3 == 0 ? 3800 + rnd() % 20000 : rnd() % 300;
				I2[i].xdata[x] = malloc(I2[i].xlen[x] + 1);
				for (uint32_t b = 0; b < I2[i].xlen[x]; b++) {
					I2[i].xdata[x][b] = (uint8_t)rnd();
				}
				CHECK(apfs_fs_setxattr(&v, I2[i].id, xn, I2[i].xdata[x], I2[i].xlen[x], 0));
			} else if (what < 88) {                                 /* removexattr */
				int nm = n2_pick(0), i;

				if (nm < 0 || I2[N2[nm].ino].nx == 0) {
					continue;
				}
				i = N2[nm].ino;
				CHECK(apfs_fs_removexattr(&v, I2[i].id, I2[i].xname[I2[i].nx - 1]));
				free(I2[i].xdata[--I2[i].nx]);
			} else if (what < 94) {                                 /* clone a file: a copy of its data and attributes */
				int nm = n2_pick(APFS_DT_REG), d = dir_pick(), i = i2_new(), nn = n2_new(), s;
				struct apfs_fs_attr a = { .mode = 0100600 };

				if (nm < 0 || i < 0 || nn < 0) {
					if (i >= 0) {
						I2[i].used = false;
					}
					if (nn >= 0) {
						N2[nn].used = false;
					}
					continue;
				}
				s = N2[nm].ino;
				CHECK(apfs_fs_make(&v, i2_id(d), name, strlen(name), 0, &a, NULL, 0, &I2[i].id));
				CHECK(apfs_fs_copy_data(&v, I2[s].id, I2[i].id));
				CHECK(apfs_fs_copy_xattrs(&v, I2[s].id, I2[i].id, false));
				I2[i].type = APFS_DT_REG;
				I2[i].mode = 0100600;
				I2[i].nlink = 1;
				I2[i].size = I2[s].size;
				I2[i].data = malloc(I2[s].size + 1);
				memcpy(I2[i].data, I2[s].data, I2[s].size);
				/* (a clone's ACL is VFS's to give: the copy leaves it behind) */
				I2[i].nx = 0;
				for (int x = 0; x < I2[s].nx; x++) {
					int y;

					if (strcmp(I2[s].xname[x], "com.apple.system.Security") == 0) {
						continue;
					}
					y = I2[i].nx++;
					strcpy(I2[i].xname[y], I2[s].xname[x]);
					I2[i].xlen[y] = I2[s].xlen[x];
					I2[i].xdata[y] = malloc(I2[s].xlen[x] + 1);
					memcpy(I2[i].xdata[y], I2[s].xdata[x], I2[s].xlen[x]);
				}
				N2[nn] = (struct mname){ true, d, i, "" };
				strcpy(N2[nn].name, name);
				I2[d].children++;
			} else if (what < 96) {                                 /* punch a hole */
				int nm = n2_pick(APFS_DT_REG), i;
				struct apfs_fs_inode before, after;
				uint64_t blocks, off, len, removed = 0;

				if (nm < 0 || I2[N2[nm].ino].size == 0) {
					continue;
				}
				i = N2[nm].ino;
				blocks = (I2[i].size + BS - 1) / BS;
				off = (rnd() % blocks) * BS;
				len = (1 + rnd() % 8) * BS;
				CHECK(apfs_fs_stat(&v, I2[i].id, &before));
				if (apfs_fs_punch(&v, I2[i].id, off + 1, BS) != EINVAL) {
					fprintf(stderr, "op %d: unaligned punch was not rejected\n", op);
					return 1;
				}
				for (uint64_t b = off / BS; b < (off + len) / BS && b * BS < before.alloced; b++) {
					uint64_t p, run;

					CHECK(apfs_fs_map(&v, I2[i].id, b, 1, false, &p, &run));
					removed += p != 0;
				}
				CHECK(apfs_fs_punch(&v, I2[i].id, off, len));
				memset(I2[i].data + off, 0, MIN(len, I2[i].size - off));
				CHECK(apfs_fs_stat(&v, I2[i].id, &after));
				if (after.size != before.size || after.alloced != before.alloced ||
				    after.sparse != before.sparse + removed * BS) {
					fprintf(stderr, "op %d: punch changed file accounting unexpectedly\n", op);
					return 1;
				}
			} else if (what < 98) {                                 /* seek for data or a hole */
				int nm = n2_pick(APFS_DT_REG), i;
				uint64_t off, expected = 0, got = 0;
				bool hole;
				int want, have;

				if (nm < 0) {
					continue;
				}
				i = N2[nm].ino;
				off = rnd() % (I2[i].size + 1);
				hole = rnd() % 2 == 0;
				want = model_seek(&v, I2[i].id, I2[i].size, off, hole, &expected);
				have = apfs_fs_seek(&v, I2[i].id, off, hole, &got);
				if (have != want || (have == 0 && got != expected) ||
				    apfs_fs_seek(&v, I2[i].id, I2[i].size, true, &got) != 0 || got != I2[i].size ||
				    apfs_fs_seek(&v, I2[i].id, I2[i].size, false, &got) != ENXIO ||
				    apfs_fs_seek(&v, I2[i].id, I2[i].size + 1, true, &got) != ENXIO) {
					fprintf(stderr, "op %d: seek result differs from the model\n", op);
					return 1;
				}
			} else {                                                /* chmod */
				int nm = n2_pick(0), i;
				struct apfs_fs_attr a;

				if (nm < 0 || I2[N2[nm].ino].type == APFS_DT_LNK) {
					continue;
				}
				i = N2[nm].ino;
				memset(&a, 0, sizeof(a));
				a.mode = (uint16_t)(rnd() % 0777);
				CHECK(apfs_fs_setattr(&v, I2[i].id, APFS_SET_MODE, &a));
				I2[i].mode = (uint16_t)((I2[i].mode & 0170000) | a.mode);
			}
		}
		/* the last transaction: everything read back through the writer itself, against the model */
		if (op >= n) {
			int bad = 0;

			for (int i = 1; i < I_MAX; i++) {
				struct apfs_fs_inode st;

				if (!I2[i].used) {
					continue;
				}
				if ((err = apfs_fs_stat(&v, I2[i].id, &st)) != 0) {
					fprintf(stderr, "stat of inode %d: %d\n", i, err);
					return 1;
				}
				if (I2[i].type != APFS_DT_DIR && st.nlink != I2[i].nlink && !I2[i].orphan) {
					fprintf(stderr, "inode %llu: %d links, the model %d\n", (unsigned long long)I2[i].id, st.nlink, I2[i].nlink);
					bad++;
				}
				if (I2[i].type == APFS_DT_REG) {
					uint8_t *got = malloc(I2[i].size + 1);
					uint64_t g;

					if (st.size != I2[i].size || apfs_fs_read(&v, I2[i].id, 0, got, I2[i].size, &g) != 0 || g != I2[i].size ||
					    memcmp(got, I2[i].data, I2[i].size) != 0) {
						fprintf(stderr, "inode %llu: contents differ (size %llu, the model %llu)\n", (unsigned long long)I2[i].id,
						    (unsigned long long)st.size, (unsigned long long)I2[i].size);
						bad++;
					}
					free(got);
				}
				for (int x = 0; x < I2[i].nx; x++) {
					uint8_t *got = malloc(I2[i].xlen[x] + 1);
					uint32_t l = 0;

					if (apfs_fs_getxattr(&v, I2[i].id, I2[i].xname[x], got, I2[i].xlen[x], &l) != 0 || l != I2[i].xlen[x] ||
					    memcmp(got, I2[i].xdata[x], l) != 0) {
						fprintf(stderr, "inode %llu: xattr %s differs\n", (unsigned long long)I2[i].id, I2[i].xname[x]);
						bad++;
					}
					free(got);
				}
				if (I2[i].type == APFS_DT_LNK) {
					char t[128];
					uint32_t l;

					if (apfs_fs_readlink(&v, I2[i].id, t, sizeof(t), &l) != 0 || l != strlen(I2[i].target) ||
					    memcmp(t, I2[i].target, l) != 0) {
						fprintf(stderr, "inode %llu: link differs\n", (unsigned long long)I2[i].id);
						bad++;
					}
				}
			}
			printf("ops2: read back through the writer: %d differences\n", bad);
			if (bad) {
				return 1;
			}
		}
		if ((err = apfs_wvol_flush(&v)) != 0 || (err = apfs_w_commit(&w)) != 0) {
			fprintf(stderr, "flush/commit: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		apfs_wvol_close(&v);
		if (w.defer) {
			/*
			 * deferred: the writes made now -- or, with APFS_WTEST_CRASH=N, at the Nth commit not at all, as if the
			 * phone stopped before they went out: what is on the image must still be a whole volume (apfsck), the
			 * one the commit before left. (The data written straight to the device meanwhile is in it too.)
			 */
			struct apfs_wiolist *l = apfs_w_take_io(&w);
			static int commits;

			if (getenv("APFS_WTEST_CRASH") && ++commits == atoi(getenv("APFS_WTEST_CRASH"))) {
				apfs_w_io_done(&w, l, EIO);
				apfs_w_close(&w);
				close(fd_dev);
				printf("ops2: stopped before commit %d went out, after %d operations\n", commits, op);
				return 0;
			}
			err = apfs_w_io_write(&w.dev, w.bs, l);
			apfs_w_io_done(&w, l, err);
			if (err != 0) {
				fprintf(stderr, "io write: %d\n", err);
				return 1;
			}
		}
		apfs_w_trim(&w, getenv("APFS_WTEST_KEEP") ? (uint64_t)atoi(getenv("APFS_WTEST_KEEP")) : 1u << 30);
	}
	apfs_w_close(&w);
	close(fd_dev);
	{
		char cp[1100], xp[1100], dp[1024];
		FILE *c, *x;

		snprintf(cp, sizeof(cp), "%s.census", path);
		snprintf(xp, sizeof(xp), "%s.xattrs", path);
		c = fopen(cp, "w");
		x = fopen(xp, "w");
		for (int nm = 0; nm < N_MAX; nm++) {
			struct minode *m;
			char p1[1200];

			if (!N2[nm].used) {
				continue;
			}
			m = &I2[N2[nm].ino];
			dir_path(N2[nm].parent, dp, sizeof(dp));
			snprintf(p1, sizeof(p1), "%s/%s", dp, N2[nm].name);
			if (m->type == APFS_DT_REG) {
				uint64_t h = 0xcbf29ce484222325ULL;

				for (uint64_t b = 0; b < m->size; b++) {
					h ^= m->data[b];
					h *= 0x100000001b3ULL;
				}
				fprintf(c, "%s\t8\t%06o\t%llu\t%016llx\n", p1, m->mode, (unsigned long long)m->size, (unsigned long long)h);
			} else if (m->type == APFS_DT_DIR) {
				fprintf(c, "%s\t4\t%06o\n", p1, m->mode);
			} else {
				fprintf(c, "%s\t10\t%s\n", p1, m->target);
			}
			for (int k = 0; k < m->nx; k++) {
				fprintf(x, "%s\t%s\t%u\n", p1, m->xname[k], m->xlen[k]);
			}
		}
		fclose(c);
		fclose(x);
	}
	{
		int orphans = 0, links = 0;

		for (int i = 1; i < I_MAX; i++) {
			orphans += I2[i].used && I2[i].orphan;
			links += I2[i].used && I2[i].nlink > 1;
		}
		printf("ops2: %d done; %d orphans left, %d files with several names\n", n, orphans, links);
	}
	return 0;
}

/*
 * Blocks in every chunk of the container allocated, then all of them freed in one transaction: giving them back changes
 * every chunk's bitmap, more than one commit can move in a container of many chunks (fq_chunk_budget). In the end as many
 * blocks must be free as before.
 */
static int
cmd_spread(const char *path)
{
	static struct apfs_w w;
	uint64_t *at, before, bpc = 32768;
	int err = 0, commits = 0;

	if (open_w(path, &w) != 0) {
		return 1;
	}
	apfs_w_set_deferred(&w, getenv("APFS_WTEST_DEFER") != NULL);
	before = apfs_w_space(&w);
	at = calloc(w.chunk_count, sizeof(*at));
#define SPREAD_COMMIT() do { \
		if ((err = apfs_w_commit(&w)) != 0) { goto bad; } \
		commits++; \
		if (w.defer) { \
			struct apfs_wiolist *l = apfs_w_take_io(&w); \
			err = apfs_w_io_write(&w.dev, w.bs, l); \
			apfs_w_io_done(&w, l, err); \
			if (err != 0) { goto bad; } \
		} \
	} while (0)
	for (uint64_t c = 0; c < w.chunk_count; c++) {
		if (apfs_w_queues_full(&w)) {
			SPREAD_COMMIT();
		}
		w.hint = c * bpc + 20000 % (c + 1 == w.chunk_count ? 1000 : bpc);
		if ((err = apfs_w_alloc_run(&w, 8, &at[c])) != 0) {
			goto bad;
		}
	}
	SPREAD_COMMIT();
	for (uint64_t c = 0; c < w.chunk_count; c++) {
		if ((err = apfs_w_free(&w, at[c], 8)) != 0) {
			goto bad;
		}
	}
	SPREAD_COMMIT();
	for (int i = 0; i < 400 && apfs_w_space(&w) < before; i++) {
		SPREAD_COMMIT();
	}
	printf("spread: %llu chunks, %d commits, free %llu, before %llu: %s\n", (unsigned long long)w.chunk_count, commits,
	    (unsigned long long)apfs_w_space(&w), (unsigned long long)before, apfs_w_space(&w) == before ? "all back" : "LOST");
	err = apfs_w_space(&w) != before;
	apfs_w_close(&w);
	close(fd_dev);
	return err;
bad:
	fprintf(stderr, "spread: %d (%s) after %d commits\n", err, w.why ? w.why : "", commits);
	return 1;
}

static struct apfs_wvol purge_v;

static int
purge_cb(void *ctx, uint64_t id)
{
	int *count = ctx;

	(*count)++;
	return apfs_fs_purge(&purge_v, id);
}

/* What a mount after a crash does: the orphans purged */
static int
cmd_purge(const char *path)
{
	static struct apfs_w w;
	int err, count = 0;

	if (open_w(path, &w) != 0 || (err = apfs_wvol_open(&w, 0, &purge_v)) != 0) {
		return 1;
	}
	if ((err = apfs_fs_orphans(&purge_v, purge_cb, &count)) != 0 || (err = apfs_wvol_flush(&purge_v)) != 0 ||
	    (err = apfs_w_commit(&w)) != 0) {
		fprintf(stderr, "purge: %d (%s)\n", err, w.why ? w.why : "");
		return 1;
	}
	apfs_wvol_close(&purge_v);
	apfs_w_close(&w);
	close(fd_dev);
	printf("purge: %d orphans\n", count);
	return 0;
}

/* ---- file-system compression ---- */

static uint8_t *
slurp(const char *dir, const char *base, const char *ext, size_t *len)
{
	char p[1024];
	uint8_t *b;
	FILE *f;

	snprintf(p, sizeof(p), "%s/%s.%s", dir, base, ext);
	*len = 0;
	if ((f = fopen(p, "rb")) == NULL) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	*len = (size_t)ftell(f);
	rewind(f);
	b = malloc(*len + 1);
	if (fread(b, 1, *len, f) != *len) {
		*len = 0;
	}
	fclose(f);
	return b;
}

/* A file packed the way Apple's library does it: the pieces, then the table before them, then the attribute */
static int
pk_make(struct apfs_wvol *v, const char *name, const uint8_t *cmpf, size_t nc, const uint8_t *head, size_t nh,
    const uint8_t *body, size_t nb, uint64_t *id)
{
	struct apfs_fs_attr a = { .mtime = 1600000000ull * 1000000000ull };
	int err = apfs_fs_create(v, APFS_ROOT_DIR_INO_NUM, name, 0644, id);

	for (size_t at = 0; err == 0 && at < nb; at += 1u << 20) {
		err = apfs_fs_write_rsrc(v, *id, body + at, (uint32_t)(nb - at < 1u << 20 ? nb - at : 1u << 20),
		    (uint32_t)(nh + at), 0);
	}
	if (err == 0 && nh != 0) {
		err = apfs_fs_write_rsrc(v, *id, head, (uint32_t)nh, 0, 0);
	}
	if (err == 0) {
		err = apfs_fs_setxattr(v, *id, "com.apple.decmpfs", cmpf, (uint32_t)nc, 0);
	}
	return err != 0 ? err : apfs_fs_setattr(v, *id, APFS_SET_MTIME, &a);
}

/* 0: the file is unpacked and right; 1: packed as before, its own data empty; -1: neither */
static int
pk_state(struct apfs_wvol *v, uint64_t id, const uint8_t *plain, size_t n, bool rsrc)
{
	struct apfs_fs_inode st;
	uint32_t l1 = 0, l2 = 0;
	uint64_t got = 0;
	uint8_t *b;
	int e1 = apfs_fs_getxattr(v, id, "com.apple.decmpfs", NULL, 0, &l1);
	int e2 = apfs_fs_getxattr(v, id, "com.apple.ResourceFork", NULL, 0, &l2), r = -1;

	if (apfs_fs_stat(v, id, &st) != 0 || st.mtime != 1600000000ull * 1000000000ull) {
		return -1;
	}
	if (e1 == 0) {
		return st.size == 0 && (e2 == 0) == rsrc ? 1 : -1;
	}
	b = malloc(n + 1);
	if (e2 != 0 && st.size == n && apfs_fs_read(v, id, 0, b, n, &got) == 0 && got == n &&
	    (plain == NULL || memcmp(b, plain, n) == 0)) {
		r = 0;
	}
	free(b);
	return r;
}

#define PK_MAX 256
static struct apfs_w pk_w;
static struct apfs_wvol pk_v;

static int
pk_open(const char *image)
{
	int err;

	if (open_w(image, &pk_w) != 0) {
		return 1;
	}
	if ((err = apfs_wvol_open(&pk_w, 0, &pk_v)) != 0) {
		fprintf(stderr, "packed: open: %d\n", err);
		return 1;
	}
	pk_v.now = 1764400000ull * 1000000000ull;
	return 0;
}

static int
pk_commit(bool close_it)
{
	int err;

	if ((err = apfs_wvol_flush(&pk_v)) != 0 || (err = apfs_w_commit(&pk_w)) != 0) {
		fprintf(stderr, "packed: commit: %d (%s)\n", err, pk_w.why ? pk_w.why : "");
		return 1;
	}
	if (close_it) {
		apfs_wvol_close(&pk_v);
		apfs_w_close(&pk_w);
		close(fd_dev);
	}
	return 0;
}

/*
 * packed IMAGE DIR [N]: DIR has NAME.cmpf (the attribute), .head and .body (the resource fork's table and pieces) and
 * .plain, one set per file. Each is packed, unpacked and compared, also after the volume is opened again; then N files
 * with damage, which must come out right or stay as they were; one of 40 MB; parts of a fork against a model.
 */
static int
cmd_packed(const char *image, const char *dir, int n)
{
	static struct { char base[128]; uint8_t *c, *h, *b, *p; size_t nc, nh, nb, np; uint64_t id; } f[PK_MAX];
	int count = 0, bad = 0, right = 0, kept = 0, err;
	DIR *d = opendir(dir);
	struct dirent *de;
	bool undone;
	uint64_t id;

	while (d != NULL && (de = readdir(d)) != NULL && count < PK_MAX) {
		char *dot = strrchr(de->d_name, '.');

		if (dot != NULL && strcmp(dot, ".cmpf") == 0) {
			snprintf(f[count].base, sizeof(f[count].base), "%.*s", (int)(dot - de->d_name), de->d_name);
			f[count].c = slurp(dir, f[count].base, "cmpf", &f[count].nc);
			f[count].h = slurp(dir, f[count].base, "head", &f[count].nh);
			f[count].b = slurp(dir, f[count].base, "body", &f[count].nb);
			f[count].p = slurp(dir, f[count].base, "plain", &f[count].np);
			count++;
		}
	}
	if (d != NULL) {
		closedir(d);
	}
	if (count == 0 || pk_open(image) != 0) {
		fprintf(stderr, "packed: nothing in %s\n", dir);
		return 1;
	}
	for (int k = 0; k < count; k++) {
		uint64_t size = 0;

		err = pk_make(&pk_v, f[k].base, f[k].c, f[k].nc, f[k].h, f[k].nh, f[k].b, f[k].nb, &f[k].id);
		if (err != 0 || pk_state(&pk_v, f[k].id, f[k].p, f[k].np, f[k].nh != 0) != 1 ||
		    apfs_fs_packed_size(&pk_v, f[k].id, &size) != 0 || size != f[k].np) {
			printf("  %s: not packed (%d)\n", f[k].base, err);
			bad++;
		} else if ((err = apfs_fs_unpack(&pk_v, f[k].id, &undone)) != 0 || !undone ||
		    pk_state(&pk_v, f[k].id, f[k].p, f[k].np, false) != 0) {
			printf("  %s: not unpacked right (%d)\n", f[k].base, err);
			bad++;
		} else if (apfs_fs_unpack(&pk_v, f[k].id, &undone) != ENODATA || !undone) {
			printf("  %s: unpacked twice\n", f[k].base);
			bad++;
		}
	}
	if (pk_commit(true) != 0 || pk_open(image) != 0) {
		return 1;
	}
	for (int k = 0; k < count; k++) {
		if (pk_state(&pk_v, f[k].id, f[k].p, f[k].np, false) != 0) {
			printf("  %s: not right after the volume was opened again\n", f[k].base);
			bad++;
		}
	}
	printf("packed: %d files as Apple's library packs them, %d bad\n", count, bad);

	rng = 4711;
	for (int t = 0; t < n; t++) {
		int k = (int)(rnd() % (uint32_t)count), what = (int)(rnd() % 4), s;
		uint8_t *c = malloc(f[k].nc + 1), *h = malloc(f[k].nh + 1), *b = malloc(f[k].nb + 1);
		size_t nb = f[k].nb, nc = f[k].nc;
		uint64_t size = 0;
		char name[32];

		memcpy(c, f[k].c, nc);
		if (f[k].nh) {
			memcpy(h, f[k].h, f[k].nh);
			memcpy(b, f[k].b, nb);
		}
		for (int q = 1 + (int)(rnd() % 4); q > 0; q--) {
			if (what == 0 && f[k].nh) {
				h[rnd() % f[k].nh] = (uint8_t)rnd();
			} else if (what == 1 && nb) {
				b[rnd() % (nb < 600 ? nb : 600)] ^= (uint8_t)(1 + rnd() % 255);
			} else if (what == 2 && nb) {
				nb = rnd() % nb;
			} else {
				c[4 + rnd() % (nc - 4)] = (uint8_t)rnd();      /* (the type and length too) */
			}
		}
		snprintf(name, sizeof(name), "damaged-%d", t);
		if ((err = pk_make(&pk_v, name, c, nc, h, f[k].nh, b, nb, &id)) != 0) {
			printf("  damaged %d: not made (%d)\n", t, err);
			bad++;
		} else {
			(void)apfs_fs_packed_size(&pk_v, id, &size);
			err = apfs_fs_unpack(&pk_v, id, &undone);
			s = pk_state(&pk_v, id, NULL, (size_t)size, f[k].nh != 0);
			if (!undone || (err != 0 && err != EINVAL) || s != (err == 0 ? 0 : 1)) {
				printf("  damaged %d (%s): %d, state %d, undone %d\n", t, f[k].base, err, s, undone);
				bad++;
			}
			right += err == 0;
			kept += err != 0;
			if ((err = apfs_fs_unlink(&pk_v, APFS_ROOT_DIR_INO_NUM, name)) != 0) {
				printf("  damaged %d: not removed (%d)\n", t, err);
				bad++;
			}
		}
		free(c);
		free(h);
		free(b);
		if (t % 50 == 49 && pk_commit(false) != 0) {
			return 1;
		}
	}
	printf("packed: %d damaged files: %d unpacked, %d refused and kept, %d bad so far\n", n, right, kept, bad);

	{       /* 40 MB of stored pieces */
		uint32_t len = 40u * 1024 * 1024 + 12345, cnt = (len + 65535) / 65536, nh = (cnt + 1) * 4;
		uint8_t c[16] = { 'f', 'p', 'm', 'c', 10 }, *p = malloc(len), *h = malloc(nh), *b = malloc(len + cnt);

		for (uint32_t i = 0; i < len; i++) {
			p[i] = (uint8_t)(i * 2654435761u >> 13);
		}
		for (uint32_t i = 0; i <= cnt; i++) {
			uint32_t from = nh + (i == cnt ? len + cnt : i * 65537);

			memcpy(h + 4 * i, &from, 4);
			if (i < cnt) {
				b[i * 65537] = 0xcc;
				memcpy(b + i * 65537 + 1, p + i * 65536, i + 1 == cnt ? len - i * 65536 : 65536);
			}
		}
		memcpy(c + 8, &len, 4);
		if ((err = pk_make(&pk_v, "big", c, 16, h, nh, b, len + cnt, &id)) != 0 ||
		    (err = apfs_fs_unpack(&pk_v, id, &undone)) != 0 || pk_state(&pk_v, id, p, len, false) != 0) {
			printf("  40 MB: %d\n", err);
			bad++;
		}
		free(p);
		free(h);
		free(b);
	}
	if (pk_commit(false) != 0) {
		return 1;
	}

	/* a fork in parts, against a model */
	for (int t = 0; t < 40; t++) {
		uint8_t *m = calloc(1, 1u << 20), *q = malloc(1u << 20), *g = malloc(1u << 20);
		uint32_t size = 0, got, span = t % 2 ? 6000 : 300000;
		char name[32];

		snprintf(name, sizeof(name), "fork-%d", t);
		err = apfs_fs_create(&pk_v, APFS_ROOT_DIR_INO_NUM, name, 0644, &id);
		for (int o = 0; o < 40 && err == 0; o++) {
			uint32_t pos = rnd() % span, len = 1 + rnd() % (o % 3 ? 5000 : span);

			for (uint32_t i = 0; i < len; i++) {
				q[i] = (uint8_t)rnd();
			}
			memcpy(m + pos, q, len);
			size = pos + len > size ? pos + len : size;
			err = apfs_fs_write_rsrc(&pk_v, id, q, len, pos, 0);
			pos = rnd() % (size + 100);
			len = rnd() % (2 * span);
			if (err == 0 && (err = apfs_fs_read_rsrc(&pk_v, id, g, len, pos, &got)) == 0 &&
			    (got != (pos >= size ? 0 : len < size - pos ? len : size - pos) || memcmp(g, m + pos, got) != 0)) {
				err = -1;
			}
			if (err == 0 && ((err = apfs_fs_getxattr(&pk_v, id, "com.apple.ResourceFork", g, 1u << 20, &got)) == 0) &&
			    (got != size || memcmp(g, m, size) != 0)) {
				err = -2;
			}
		}
		if (err != 0) {
			printf("  fork %d: %d\n", t, err);
			bad++;
		}
		free(m);
		free(q);
		free(g);
	}
	if (pk_commit(true) != 0) {
		return 1;
	}
	printf("packed: %d bad\n", bad);
	return bad != 0;
}

int
main(int argc, char **argv)
{
	if (argc >= 4 && strcmp(argv[1], "packed") == 0) {
		return cmd_packed(argv[2], argv[3], argc > 4 ? atoi(argv[4]) : 500);
	}
	if (argc >= 3 && strcmp(argv[1], "purge") == 0) {
		return cmd_purge(argv[2]);
	}
	if (argc >= 3 && strcmp(argv[1], "spread") == 0) {
		return cmd_spread(argv[2]);
	}
	if (argc >= 5 && strcmp(argv[1], "ops2") == 0) {
		return cmd_ops2(argv[2], atoi(argv[3]), (uint32_t)atoi(argv[4]), argc > 5 ? atoi(argv[5]) : 10);
	}
	if (argc >= 5 && strcmp(argv[1], "ops") == 0) {
		return cmd_ops(argv[2], atoi(argv[3]), (uint32_t)atoi(argv[4]), argc > 5 ? atoi(argv[5]) : 10);
	}
	if (argc >= 4 && strcmp(argv[1], "files") == 0) {
		return cmd_files(argv[2], atoi(argv[3]), argc > 4 ? (uint32_t)atoi(argv[4]) : 1);
	}
	if (argc >= 4 && strcmp(argv[1], "mkdirs") == 0) {
		return cmd_mkdirs(argv[2], atoi(argv[3]), argc > 4 ? atoi(argv[4]) : 1000000);
	}
	if (argc >= 3 && strcmp(argv[1], "commit") == 0) {
		return cmd_commit(argv[2], argc > 3 ? atoi(argv[3]) : 1);
	}
	if (argc == 3 && strcmp(argv[1], "repack") == 0) {
		return cmd_repack(argv[2]);
	}
	fprintf(stderr, "usage: apfs-wtest commit IMAGE [N] | repack IMAGE\n");
	return 2;
}
