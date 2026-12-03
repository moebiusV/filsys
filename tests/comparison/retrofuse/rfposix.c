/* rfposix.c - run an operation script (opscript(5)) on a mounted directory.
 *
 *     rfposix ROOT SCRIPT
 *
 * ROOT is a directory: a filsys FUSE mount (mount.filsys), or a plain host directory used as
 * the POSIX reference.  Script paths are taken relative to ROOT.  The output is rfdrv's: "op N
 * TEXT = RESULT" for each operation, then "dump" and one line per entry (PATH TYPE PERM NLINK
 * SIZE HASH), sorted by name, directories followed into.  A directory the script left
 * without read or search permission for its owner is given them while it is dumped and
 * then put back, and a file without read permission is given it while it is hashed, so the
 * dump sees what root would.  An entry it still cannot lstat prints as
 * "PATH ? 0 0 0 lstat:ERRNO", a directory it cannot open as PATH followed by a slash and a
 * star, then "? 0 0 0 opendir:ERRNO"
 * (rfposix.py stopped with a traceback).  hash is rfdrv's alone (ENOSYS here).
 *
 * It replaced rfposix.py (2026-12-03), so that the three drivers read their scripts through the
 * one parser generated from grammars/opscript.hbnf.
 *
 * SPDX-License-Identifier: ISC */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "opscript.h"

static const char *root;

static const char *ename(int e)
{
	static char b[32];
	if (e == 0)
		return "0";
	const char *n = strerrorname_np(e);
	if (n)
		return n;
	snprintf(b, sizeof b, "E%d", e);
	return b;
}

/* ROOT joined with a script path, its leading slashes dropped. */
static const char *at(const char *p, char *buf, size_t n)
{
	while (*p == '/')
		p++;
	snprintf(buf, n, "%s/%s", root, p);
	return buf;
}

static unsigned char pat(uint64_t x, unsigned seed)
{
	return (unsigned char)((((x + 1) * ((uint64_t)seed * 2 + 1) * 0x9E3779B1u) & 0xFFFFFFFFu) >> 24);
}

static uint64_t fnv(uint64_t h, const unsigned char *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		h ^= p[i];
		h *= 0x100000001b3ULL;
	}
	return h;
}

/* 0, an errno, or -1 for a verify that read other bytes (EBADDATA). */
static int rw(const char *p, uint64_t off, uint64_t len, unsigned seed, int verify)
{
	int fd = open(p, verify ? O_RDONLY : O_RDWR);
	if (fd < 0)
		return errno;
	unsigned char b[4096], want[4096];
	int rc = 0;
	for (uint64_t done = 0; done < len && rc == 0; ) {
		size_t n = len - done < sizeof b ? (size_t)(len - done) : sizeof b;
		for (size_t i = 0; i < n; i++)
			want[i] = pat(off + done + i, seed);
		ssize_t r = verify ? pread(fd, b, n, (off_t)(off + done))
		                   : pwrite(fd, want, n, (off_t)(off + done));
		if (r < 0)
			rc = errno;
		else if ((size_t)r != n)
			rc = verify ? -1 : ENOSPC;
		else if (verify && memcmp(b, want, n))
			rc = -1;
		done += n;
	}
	close(fd);
	return rc;
}

static int run_op(const struct opscript *sc, int i)
{
	char a[4096], b[4096];
	const char *p1 = at(opscript_path(sc, i), a, sizeof a);
	mode_t perm = (mode_t)opscript_perm(sc, i);
	int fd;
	switch (opscript_kind(sc, i)) {
	case OPS_CREATE:
	case OPS_OCREAT:
		fd = open(p1, O_CREAT | O_WRONLY | (opscript_kind(sc, i) == OPS_CREATE ? O_EXCL : 0), perm);
		if (fd < 0)
			return errno;
		close(fd);
		return 0;
	case OPS_WRITE:
	case OPS_VERIFY:
		return rw(p1, opscript_num(sc, i, 0), opscript_num(sc, i, 1),
		          (unsigned)opscript_num(sc, i, 2), opscript_kind(sc, i) == OPS_VERIFY);
	case OPS_TRUNC:   return truncate(p1, (off_t)opscript_num(sc, i, 0)) ? errno : 0;
	case OPS_UNLINK:  return unlink(p1) ? errno : 0;
	case OPS_MKDIR:   return mkdir(p1, perm) ? errno : 0;
	case OPS_RMDIR:   return rmdir(p1) ? errno : 0;
	case OPS_RENAME:  return rename(p1, at(opscript_path2(sc, i), b, sizeof b)) ? errno : 0;
	case OPS_LINK:    return link(p1, at(opscript_path2(sc, i), b, sizeof b)) ? errno : 0;
	case OPS_CHMOD:   return chmod(p1, perm) ? errno : 0;
	case OPS_SYMLINK: /* the target as written, not under ROOT */
		return symlink(opscript_path(sc, i), at(opscript_path2(sc, i), b, sizeof b)) ? errno : 0;
	case OPS_SYNC:    sync(); return 0;
	default:          return ENOSYS;
	}
}

static int byname(const void *x, const void *y)
{
	return strcmp(*(char *const *)x, *(char *const *)y);
}

static void dump(const char *rel)
{
	char dir[4096];
	at(rel, dir, sizeof dir);
	/* A script may leave a directory its owner cannot read or search (chmod 600 or 300).
	 * Give the owner rwx for the time of the dump and put the mode back after, so that
	 * the tree is seen whole as an ordinary user and the dump still prints the mode the
	 * script left.  Only the change time differs, which the dump does not print. */
	struct stat ds;
	int restore = 0;
	if (lstat(dir, &ds) == 0 && (ds.st_mode & 0700) != 0700) {
		if (chmod(dir, (ds.st_mode & 07777) | 0700) == 0)
			restore = 1;
	}
	DIR *d = opendir(dir);
	if (!d) {   /* shown, not skipped: we could not give ourselves the permission */
		printf("%s/* ? 0 0 0 opendir:%s\n", rel, ename(errno));
		goto out;
	}
	char **v = NULL;
	size_t n = 0, cap = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		if (n == cap) {
			cap = cap ? 2 * cap : 32;
			char **nv = realloc(v, cap * sizeof *nv);
			if (!nv) { perror("rfposix"); exit(1); }
			v = nv;
		}
		size_t len = strlen(e->d_name) + 1;
		if (!(v[n] = malloc(len))) { perror("rfposix"); exit(1); }
		memcpy(v[n++], e->d_name, len);
	}
	closedir(d);
	qsort(v, n, sizeof *v, byname);
	for (size_t k = 0; k < n; k++) {
		char p[4096], full[4096], h[64] = "-";
		snprintf(p, sizeof p, "%s/%s", rel, v[k]);
		at(p, full, sizeof full);
		struct stat st;
		if (lstat(full, &st)) {   /* in a directory without x permission */
			printf("%s ? 0 0 0 lstat:%s\n", p, ename(errno));
			free(v[k]);
			continue;
		}
		char t = 'p';
		if (S_ISREG(st.st_mode)) {
			t = 'f';
			/* the same for a file its owner cannot read: lend u+r, put the mode back */
			int lent = (st.st_mode & 0400) == 0 && chmod(full, (st.st_mode & 07777) | 0400) == 0;
			int fd = open(full, O_RDONLY);
			if (fd < 0) {
				snprintf(h, sizeof h, "open:%s", ename(errno));
			} else {
				uint64_t hv = 0xcbf29ce484222325ULL;
				unsigned char buf[65536];
				ssize_t r;
				while ((r = read(fd, buf, sizeof buf)) > 0)
					hv = fnv(hv, buf, (size_t)r);
				close(fd);
				snprintf(h, sizeof h, "%016llx", (unsigned long long)hv);
			}
			if (lent && chmod(full, st.st_mode & 07777) != 0)
				fprintf(stderr, "rfposix: cannot restore the mode of %s: %s\n", full, strerror(errno));
		} else if (S_ISDIR(st.st_mode)) {
			t = 'd';
		} else if (S_ISLNK(st.st_mode)) {
			t = 'l';
			char tg[4096];
			ssize_t r = readlink(full, tg, sizeof tg);
			snprintf(h, sizeof h, "%016llx", (unsigned long long)
			         fnv(0xcbf29ce484222325ULL, (const unsigned char *)tg, r > 0 ? (size_t)r : 0));
		} else if (S_ISCHR(st.st_mode)) {
			t = 'c';
		} else if (S_ISBLK(st.st_mode)) {
			t = 'b';
		}
		printf("%s %c %o %lu %lld %s\n", p, t, (unsigned)(st.st_mode & 07777),
		       (unsigned long)st.st_nlink, (long long)st.st_size, h);
		if (t == 'd')
			dump(p);
		free(v[k]);
	}
	free(v);
out:
	if (restore && chmod(dir, ds.st_mode & 07777) != 0)
		fprintf(stderr, "rfposix: cannot restore the mode of %s: %s\n", dir, strerror(errno));
}

int main(int argc, char **argv)
{
	if (argc != 3) {
		fprintf(stderr, "usage: rfposix ROOT SCRIPT\n");
		return 2;
	}
	root = argv[1];
	struct opscript *sc = opscript_load(argv[2]);   /* errors printed */
	if (!sc)
		return 2;
	umask(0);
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int i = 0; i < opscript_count(sc); i++) {
		int rc = run_op(sc, i);
		printf("op %d %s = %s\n", opscript_line(sc, i), opscript_text(sc, i),
		       rc < 0 ? "EBADDATA" : ename(rc));
	}
	opscript_free(sc);
	printf("dump\n");
	dump("");
	return 0;
}
