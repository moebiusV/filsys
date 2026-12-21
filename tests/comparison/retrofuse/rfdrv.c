/*
 * rfdrv.c - drive one retro-fuse edition through its C API (src/<ed>fs.c)
 * with a small script, for the filsys / retro-fuse comparison.
 *
 * Built once per edition (see build.sh): rfdrv-v6, rfdrv-v7, rfdrv-bsd29,
 * rfdrv-bsd211.  The image must be a plain file holding only the filesystem.
 *
 *   rfdrv-ED mkfs IMAGE FSBLOCKS ISIZE      make a filesystem (retro-fuse's mkfs;
 *                                            ISIZE is the inode-ratio on bsd211;
 *                                            0 = the edition's default)
 *   rfdrv-ED run IMAGE SCRIPT [MODE N]      mount, arm the dskio fault hook
 *                                            (MODE N, see dskio-fault-hook.patch),
 *                                            run SCRIPT, unmount (sync), print
 *                                            counters, then remount and dump the tree
 *
 * SCRIPT is an operation script, opscript(5) (../opscript.5), read by the
 * parser generated from grammars/opscript.hbnf that fsdrv and rfposix also
 * use:  create P MODE | ocreat P MODE | write P OFF LEN SEED |
 * verify P OFF LEN SEED | trunc P LEN | unlink P | mkdir P MODE | rmdir P |
 * rename A B | link A B | chmod P MODE | symlink T P | hash P | sync | # comment.
 * MODE is octal.  Each operation prints "op N TEXT = RESULT", RESULT being 0
 * or an errno name; verify prints EBADDATA when it reads wrong bytes.
 *
 * The dump prints one line per entry, sorted, depth first:
 *   PATH TYPE PERM NLINK SIZE HASH
 * TYPE is f d l c b p; PERM is octal; HASH is FNV-1a 64 of the contents of
 * a regular file or the target of a symbolic link, "-" otherwise.
 */
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include "dskio.h"
#include "rfops.h"
#include "opscript.h"

extern void dsk_fault_arm(int mode, long n);
extern long dsk_nwrites, dsk_nreads, dsk_faults_hit;

static const struct rfops *F = &RFOPS;

static uint8_t pat(uint64_t x, unsigned seed)
{
	return (uint8_t)((((x + 1) * (seed * 2 + 1) * 0x9E3779B1u) & 0xffffffffu) >> 24);
}

static const char *ename(int rc)
{
	static char b[32];
	if (rc >= 0)
		return "0";
	const char *n = strerrorname_np(-rc);
	if (n)
		return n;
	snprintf(b, sizeof b, "E%d", -rc);
	return b;
}

static int do_write(const char *p, uint64_t off, uint64_t len, unsigned seed)
{
	int fd = F->open(p, O_RDWR, 0);
	if (fd < 0)
		return fd;
	uint8_t buf[4096];
	int rc = 0;
	uint64_t done = 0;
	while (done < len) {
		size_t n = len - done < sizeof buf ? (size_t)(len - done) : sizeof buf;
		for (size_t i = 0; i < n; i++)
			buf[i] = pat(off + done + i, seed);
		ssize_t w = F->pwrite(fd, buf, n, (off_t)(off + done));
		if (w < 0) { rc = (int)w; break; }
		if ((size_t)w != n) { rc = -ENOSPC; break; }
		done += n;
	}
	int c = F->close(fd);
	return rc ? rc : c;
}

static int do_verify(const char *p, uint64_t off, uint64_t len, unsigned seed)
{
	int fd = F->open(p, O_RDONLY, 0);
	if (fd < 0)
		return fd;
	uint8_t buf[4096];
	int rc = 0;
	uint64_t done = 0;
	while (done < len) {
		size_t n = len - done < sizeof buf ? (size_t)(len - done) : sizeof buf;
		ssize_t r = F->pread(fd, buf, n, (off_t)(off + done));
		if (r < 0) { rc = (int)r; break; }
		if ((size_t)r != n) { rc = 1; break; }
		for (size_t i = 0; i < n; i++)
			if (buf[i] != pat(off + done + i, seed)) { rc = 1; break; }
		if (rc)
			break;
		done += n;
	}
	F->close(fd);
	return rc;
}

static uint64_t fnv(uint64_t h, const uint8_t *p, size_t n);

/* hash P: print the FNV-1a 64 of P's contents (read through the path) */
static int do_hash(const char *p)
{
	int fd = F->open(p, O_RDONLY, 0);
	if (fd < 0)
		return fd;
	uint64_t h = 0xcbf29ce484222325ULL;
	uint8_t b[4096];
	off_t o = 0;
	ssize_t r;
	while ((r = F->pread(fd, b, sizeof b, o)) > 0) { h = fnv(h, b, (size_t)r); o += r; }
	F->close(fd);
	printf("hash %s %016llx %lld\n", p, (unsigned long long)h, (long long)o);
	return r < 0 ? (int)r : 0;
}

static int do_ocreat(const char *p, mode_t m)
{
	int fd = F->open(p, O_CREAT | O_RDWR, m);
	if (fd < 0)
		return fd;
	return F->close(fd);
}

static void run_op(const struct opscript *sc, int i)
{
	const char *p1 = opscript_path(sc, i), *p2 = opscript_path2(sc, i);
	mode_t perm = (mode_t)opscript_perm(sc, i);
	unsigned long long n0 = opscript_num(sc, i, 0), n1 = opscript_num(sc, i, 1);
	unsigned seed = (unsigned)opscript_num(sc, i, 2);
	int rc = -ENOSYS;
	switch (opscript_kind(sc, i)) {
	case OPS_CREATE:  rc = F->mknod(p1, S_IFREG | perm, 0); break;
	case OPS_OCREAT:  rc = do_ocreat(p1, perm); break;
	case OPS_WRITE:   rc = do_write(p1, n0, n1, seed); break;
	case OPS_VERIFY:  rc = do_verify(p1, n0, n1, seed); break;
	case OPS_TRUNC:   rc = F->truncate(p1, (off_t)n0); break;
	case OPS_UNLINK:  rc = F->unlink(p1); break;
	case OPS_MKDIR:   rc = F->mkdir(p1, perm); break;
	case OPS_RMDIR:   rc = F->rmdir(p1); break;
	case OPS_RENAME:  rc = F->rename(p1, p2); break;
	case OPS_LINK:    rc = F->link(p1, p2); break;
	case OPS_CHMOD:   rc = F->chmod(p1, perm); break;
	case OPS_SYMLINK: rc = F->symlink ? F->symlink(p1, p2) : -ENOSYS; break;
	case OPS_HASH:    rc = do_hash(p1); break;
	case OPS_SYNC:    rc = F->sync(); break;
	default:          break;
	}
	if (rc == 1)
		printf("op %d %s = EBADDATA\n", opscript_line(sc, i), opscript_text(sc, i));
	else
		printf("op %d %s = %s\n", opscript_line(sc, i), opscript_text(sc, i), ename(rc));
	fflush(stdout);
}

/* ---- dump ---- */
struct ent { char name[256]; struct stat st; };
struct elist { struct ent *v; size_t n, cap; };

static int collect(const char *name, const struct stat *st, void *ctx)
{
	struct elist *l = ctx;
	if (!strcmp(name, ".") || !strcmp(name, ".."))
		return 0;
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 16;
		l->v = realloc(l->v, l->cap * sizeof *l->v);
	}
	snprintf(l->v[l->n].name, sizeof l->v[l->n].name, "%s", name);
	l->v[l->n].st = *st;
	l->n++;
	return 0;
}

static int cmpent(const void *a, const void *b)
{
	return strcmp(((const struct ent *)a)->name, ((const struct ent *)b)->name);
}

static uint64_t fnv(uint64_t h, const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001b3ULL; }
	return h;
}

static void dump(const char *dir)
{
	struct elist l = { 0 };
	int rc = F->enumdir(dir, collect, &l);
	if (rc < 0) {
		printf("dump-error %s %s\n", dir, ename(rc));
		return;
	}
	qsort(l.v, l.n, sizeof *l.v, cmpent);
	for (size_t i = 0; i < l.n; i++) {
		char p[1024];
		snprintf(p, sizeof p, "%s/%s", strcmp(dir, "/") ? dir : "", l.v[i].name);
		/* the attributes enumdir returned come from the entry's own inode
		 * (lstat-like); F->stat would follow a symbolic link */
		struct stat st = l.v[i].st;
		char t = '?';
		char hash[32] = "-";
		switch (st.st_mode & S_IFMT) {
		case S_IFREG: {
			t = 'f';
			uint64_t h = 0xcbf29ce484222325ULL;
			int fd = F->open(p, O_RDONLY, 0);
			if (fd >= 0) {
				uint8_t b[4096];
				off_t o = 0;
				ssize_t r;
				while ((r = F->pread(fd, b, sizeof b, o)) > 0) { h = fnv(h, b, (size_t)r); o += r; }
				F->close(fd);
				snprintf(hash, sizeof hash, "%016llx", (unsigned long long)h);
			} else
				snprintf(hash, sizeof hash, "open:%s", ename(fd));
			break;
		}
		case S_IFDIR: t = 'd'; break;
		case S_IFLNK: {
			t = 'l';
			char b[1024];
			ssize_t r = F->readlink ? F->readlink(p, b, sizeof b) : -ENOSYS;
			if (r >= 0)
				snprintf(hash, sizeof hash, "%016llx", (unsigned long long)fnv(0xcbf29ce484222325ULL, (uint8_t *)b, (size_t)r));
			break;
		}
		case S_IFCHR: t = 'c'; break;
		case S_IFBLK: t = 'b'; break;
		case S_IFIFO: t = 'p'; break;
		}
		printf("%s %c %o %lu %lld %s\n", p, t, (unsigned)(st.st_mode & 07777),
		       (unsigned long)st.st_nlink, (long long)st.st_size, hash);
		if (t == 'd')
			dump(p);
	}
	free(l.v);
}

static int openimg(const char *img)
{
	int rc = dsk_open(img, 0, 0, 0, 0, 0);
	if (rc < 0) {
		fprintf(stderr, "dsk_open %s: %s\n", img, strerror(-rc));
		exit(2);
	}
	return rc;
}

/* A command-line number: all digits, in range, or the program stops. */
static long num(const char *s) {
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno || end == s || *end || v < 0 || v > INT_MAX) {
        fprintf(stderr, "not a number: %s\n", s);
        exit(2);
    }
    return v;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc >= 5 && !strcmp(argv[1], "mkfs")) {
		uint32_t blocks = (uint32_t)strtoul(argv[3], 0, 10);
		int rc = dsk_open(argv[2], (off_t)blocks * (F->bsize / 512), 0, 1, 1, 0);
		if (rc < 0) { fprintf(stderr, "dsk_open: %s\n", strerror(-rc)); return 2; }
		rc = F->mkfs(blocks, (uint32_t)strtoul(argv[4], 0, 10));
		printf("mkfs = %s\n", ename(rc));
		if (rc == 0) {
			F->init(0);
			F->shutdown();
		}
		dsk_close();
		return rc ? 1 : 0;
	}
	if (argc >= 4 && !strcmp(argv[1], "run")) {
		struct opscript *sc = opscript_load(argv[3]);   /* errors printed */
		if (!sc) return 2;
		openimg(argv[2]);
		int rc = F->init(0);
		if (rc < 0) { printf("init = %s\n", ename(rc)); return 1; }
		/* RF_UID=uid:gid runs the script as that user, as retro-fuse's FUSE
		 * front end does for each request (setfscontext); default root. */
		const char *u = getenv("RF_UID");
		if (u) {
			char *end;
			unsigned uid = (unsigned)strtoul(u, &end, 10);
			unsigned gid = *end == ':' ? (unsigned)strtoul(end + 1, NULL, 10) : 0;
			F->setreuid(uid, uid);
			F->setregid(gid, gid);
		}
		if (argc >= 6)
			dsk_fault_arm((int)num(argv[4]), num(argv[5]));
		else
			dsk_fault_arm(0, 0);
		for (int i = 0; i < opscript_count(sc); i++)
			run_op(sc, i);
		opscript_free(sc);
		rc = F->shutdown();
		printf("shutdown = %s\n", ename(rc));
		printf("counts writes=%ld reads=%ld faults=%ld\n", dsk_nwrites, dsk_nreads, dsk_faults_hit);
		dsk_fault_arm(0, 0);
		rc = F->init(0);
		if (rc < 0) { printf("reinit = %s\n", ename(rc)); return 1; }
		struct statvfs sv;
		if (F->statfs("/", &sv) == 0)
			printf("statfs bfree=%llu ffree=%llu\n", (unsigned long long)sv.f_bfree, (unsigned long long)sv.f_ffree);
		printf("dump\n");
		dump("/");
		F->shutdown();
		dsk_close();
		return 0;
	}
	fprintf(stderr, "usage: %s mkfs IMAGE FSBLOCKS ISIZE | run IMAGE SCRIPT [MODE N]\n", argv[0]);
	return 2;
}
