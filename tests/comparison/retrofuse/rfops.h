/* rfops.h - one table of operations over retro-fuse's four per-edition C
 * APIs (src/<ed>fs.h), so that one driver (rfdrv.c) can test all of them.
 * Each ops_<ed>.c fills the table for its edition. */
#ifndef RFOPS_H
#define RFOPS_H
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

typedef int (*rf_enum_fn)(const char *name, const struct stat *st, void *ctx);

struct rfops {
	const char *edition;	/* fsck.filsys -v name */
	int bsize;		/* filesystem block size in bytes */
	int (*init)(int ro);
	int (*shutdown)(void);
	int (*mkfs)(uint32_t fsblocks, uint32_t isize_or_iratio);
	int (*open)(const char *p, int flags, mode_t mode);
	int (*close)(int fd);
	ssize_t (*pread)(int fd, void *b, size_t n, off_t off);
	ssize_t (*pwrite)(int fd, const void *b, size_t n, off_t off);
	int (*truncate)(const char *p, off_t len);
	int (*stat)(const char *p, struct stat *st);
	int (*unlink)(const char *p);
	int (*rename)(const char *a, const char *b);
	int (*link)(const char *a, const char *b);
	int (*mknod)(const char *p, mode_t mode, dev_t dev);
	int (*chmod)(const char *p, mode_t mode);
	int (*mkdir)(const char *p, mode_t mode);
	int (*rmdir)(const char *p);
	int (*enumdir)(const char *p, rf_enum_fn fn, void *ctx);
	int (*sync)(void);
	int (*statfs)(const char *p, struct statvfs *sv);
	int (*symlink)(const char *t, const char *p);	/* NULL if none */
	ssize_t (*readlink)(const char *p, char *b, size_t n); /* NULL if none */
	int (*setreuid)(uid_t r, uid_t e);
	int (*setregid)(gid_t r, gid_t e);
};

extern const struct rfops RFOPS;
#endif
