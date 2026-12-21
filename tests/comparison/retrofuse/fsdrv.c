/*
 * fsdrv.c - run an rfdrv script through the filsys library (filsys.h), with
 * the same fault modes as rfdrv's dskio hook, so that crash-prefix and fault
 * runs can be made on both programs with the same operations.
 *
 *   fsdrv EDITION run IMAGE SCRIPT [MODE N]
 *
 * MODE (applied to filsys's byte-slice transport, filsys_set_io):
 *   1 fail the N-th write with -EIO      2 fail the N-th read with -EIO
 *   3 _exit(77) on write N+1 (N writes land: a crash prefix)
 * SCRIPT is an operation script, opscript(5); the output format is rfdrv's
 * (op lines, "counts", "dump").
 * Build: see build.sh (links the filsys tree's libfilsys.a).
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
#include "filsys.h"
#include "filsys_ops.h"
#include "opscript.h"

static int fmode, trace;
static long fn, nw, nr, hits;

static int h_read(filsys_edition_t *fs, void *b, size_t n, off_t off)
{
	nr++;
	if (fmode == 2 && nr == fn) { hits++; return -EIO; }
	return filsys_io_file.read(fs, b, n, off);
}
static int h_write(filsys_edition_t *fs, const void *b, size_t n, off_t off)
{
	nw++;
	if (trace)
		fprintf(stderr, "write %ld off %lld len %zu blk %lld\n", nw, (long long)off, n, (long long)(off / 512));
	if (fmode == 1 && nw == fn) { hits++; return -EIO; }
	if (fmode == 3 && nw > fn) _exit(77);
	return filsys_io_file.write(fs, b, n, off);
}
static const filsys_io_t hook_io = { h_read, h_write, NULL, NULL };

static filsys_t *FS;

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

static int exists(const char *p)
{
	uint32_t ino;
	return filsys_lookup(FS, p, &ino, NULL);
}

static int do_write(const char *p, uint64_t off, uint64_t len, unsigned seed)
{
	int rc = exists(p);
	if (rc)
		return rc;
	uint8_t buf[4096];
	uint64_t done = 0;
	while (done < len) {
		size_t n = len - done < sizeof buf ? (size_t)(len - done) : sizeof buf;
		for (size_t i = 0; i < n; i++)
			buf[i] = pat(off + done + i, seed);
		ssize_t w = filsys_write(FS, p, buf, n, (off_t)(off + done));
		if (w < 0) return (int)w;
		if ((size_t)w != n) return -ENOSPC;
		done += n;
	}
	return 0;
}

static int do_verify(const char *p, uint64_t off, uint64_t len, unsigned seed)
{
	uint8_t buf[4096];
	uint64_t done = 0;
	int rc = exists(p);
	if (rc)
		return rc;
	while (done < len) {
		size_t n = len - done < sizeof buf ? (size_t)(len - done) : sizeof buf;
		ssize_t r = filsys_read(FS, p, buf, n, (off_t)(off + done));
		if (r < 0) return (int)r;
		if ((size_t)r != n) return 1;
		for (size_t i = 0; i < n; i++)
			if (buf[i] != pat(off + done + i, seed)) return 1;
		done += n;
	}
	return 0;
}

static void run_op(const struct opscript *sc, int i)
{
	const char *p1 = opscript_path(sc, i), *p2 = opscript_path2(sc, i);
	mode_t perm = (mode_t)opscript_perm(sc, i);
	unsigned long long n0 = opscript_num(sc, i, 0), n1 = opscript_num(sc, i, 1);
	unsigned seed = (unsigned)opscript_num(sc, i, 2);
	int rc = -ENOSYS;
	uint32_t ino;
	switch (opscript_kind(sc, i)) {
	case OPS_CREATE:
	case OPS_OCREAT:
		rc = filsys_create(FS, p1, S_IFREG | perm, 0, 0, &ino);
		if (rc == -EEXIST && opscript_kind(sc, i) == OPS_OCREAT)
			rc = 0;
		break;
	case OPS_WRITE:   rc = do_write(p1, n0, n1, seed); break;
	case OPS_VERIFY:  rc = do_verify(p1, n0, n1, seed); break;
	case OPS_TRUNC:   rc = filsys_truncate(FS, p1, (off_t)n0); break;
	case OPS_UNLINK:  rc = filsys_unlink(FS, p1, 0); break;
	case OPS_MKDIR:   rc = filsys_mkdir(FS, p1, perm, 0, 0); break;
	case OPS_RMDIR:   rc = filsys_rmdir(FS, p1); break;
	case OPS_RENAME:  rc = filsys_rename(FS, p1, p2, 0, 0); break;
	case OPS_LINK:    rc = filsys_link(FS, p1, p2); break;
	case OPS_CHMOD:   rc = filsys_chmod(FS, p1, perm); break;
	case OPS_SYMLINK: rc = filsys_symlink(FS, p1, p2); break;
	case OPS_SYNC:    rc = filsys_sync(FS); break;
	default:          break;   /* hash: rfdrv's alone */
	}
	if (rc == 1)
		printf("op %d %s = EBADDATA\n", opscript_line(sc, i), opscript_text(sc, i));
	else
		printf("op %d %s = %s\n", opscript_line(sc, i), opscript_text(sc, i), ename(rc));
}

static uint64_t fnv(uint64_t h, const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001b3ULL; }
	return h;
}

struct ent { char name[256]; };
static int cmpent(const void *a, const void *b) { return strcmp(a, b); }

static void dump(const char *dir)
{
	uint32_t dino;
	if (filsys_lookup(FS, dir, &dino, NULL)) { printf("dump-error %s\n", dir); return; }
	filsys_iter_t it;
	struct ent *v = NULL;
	size_t cnt = 0, cap = 0;
	int rc = filsys_dir_seek(FS, dino, 0, &it);
	if (rc < 0) { printf("dump-error %s %s\n", dir, ename(rc)); return; }
	uint32_t ino; const char *nm; uint16_t nl; uint64_t next;
	while (filsys_dir_next(&it, &ino, &nm, &nl, &next) == 1) {
		if ((nl == 1 && nm[0] == '.') || (nl == 2 && nm[0] == '.' && nm[1] == '.'))
			continue;
		if (cnt == cap) { cap = cap ? cap * 2 : 16; v = realloc(v, cap * sizeof *v); }
		snprintf(v[cnt].name, sizeof v[cnt].name, "%.*s", (int)nl, nm);
		cnt++;
	}
	filsys_dir_release(&it);
	qsort(v, cnt, sizeof *v, cmpent);
	for (size_t i = 0; i < cnt; i++) {
		char p[1024];
		snprintf(p, sizeof p, "%s/%s", strcmp(dir, "/") ? dir : "", v[i].name);
		filsys_inode_t ip;
		filsys_stat_t st;
		if (filsys_lookup(FS, p, &ino, &ip) || filsys_stat_inode(FS, &ip, &st)) { printf("%s ?\n", p); continue; }
		char t = '?', hash[32] = "-";
		switch (st.mode & S_IFMT) {
		case S_IFREG: {
			t = 'f';
			uint64_t h = 0xcbf29ce484222325ULL;
			uint8_t b[4096]; off_t o = 0; ssize_t r;
			while ((r = filsys_read(FS, p, b, sizeof b, o)) > 0) { h = fnv(h, b, (size_t)r); o += r; }
			snprintf(hash, sizeof hash, "%016llx", (unsigned long long)h);
			break;
		}
		case S_IFDIR: t = 'd'; break;
		case S_IFLNK: {
			t = 'l';
			char b[1024];
			ssize_t r = filsys_readlink(FS, p, b, sizeof b);
			if (r >= 0)
				snprintf(hash, sizeof hash, "%016llx", (unsigned long long)fnv(0xcbf29ce484222325ULL, (uint8_t *)b, (size_t)r));
			break;
		}
		case S_IFCHR: t = 'c'; break;
		case S_IFBLK: t = 'b'; break;
		case S_IFIFO: t = 'p'; break;
		}
		printf("%s %c %o %u %llu %s\n", p, t, st.mode & 07777u, st.nlink,
		       (unsigned long long)st.size, hash);
		if (t == 'd')
			dump(p);
	}
	free(v);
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
	if (argc < 5 || strcmp(argv[2], "run")) {
		fprintf(stderr, "usage: %s EDITION run IMAGE SCRIPT [MODE N]\n", argv[0]);
		return 2;
	}
	int ed = filsys_edition_by_name(argv[1]);
	if (ed < 0) { fprintf(stderr, "bad edition\n"); return 2; }
	struct opscript *sc = opscript_load(argv[4]);   /* errors printed */
	if (!sc) return 2;
	int rc = filsys_open(&FS, ed, argv[3], 0, 0, 0, 0, NULL);
	if (rc) { printf("init = %s\n", ename(rc)); return 1; }
	filsys_set_io(FS, &hook_io);
	trace = getenv("FSDRV_TRACE") != NULL;
	if (argc >= 7) { fmode = (int)num(argv[5]); fn = num(argv[6]); }
	nw = nr = hits = 0;
	for (int i = 0; i < opscript_count(sc); i++)
		run_op(sc, i);
	opscript_free(sc);
	rc = filsys_close(FS);
	printf("shutdown = %s\n", ename(rc));
	printf("counts writes=%ld reads=%ld faults=%ld\n", nw, nr, hits);
	fmode = 0;
	rc = filsys_open(&FS, ed, argv[3], 0, 0, 0, 0, NULL);
	if (rc) { printf("reinit = %s\n", ename(rc)); return 1; }
	filsys_statfs_t sf;
	if (filsys_statfs(FS, &sf) == 0)
		printf("statfs bfree=%llu ffree=%llu\n", (unsigned long long)sf.bfree, (unsigned long long)sf.ffree);
	printf("dump\n");
	dump("/");
	filsys_close(FS);
	return 0;
}
