/* posix.h - the POSIX calls the tools use that mingw-w64 lacks, for the native
 * Windows build.  The build includes this ahead of every file (configure.ac);
 * filsys_sys.h has the types.
 *
 * SPDX-License-Identifier: ISC */
#ifndef FILSYS_WIN_POSIX_H
#define FILSYS_WIN_POSIX_H

#include <fcntl.h>
#include <io.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "filsys_sys.h"

/* Positional I/O and flush on a C runtime descriptor. */
ssize_t pread(int fd, void *buf, size_t n, off_t off);
ssize_t pwrite(int fd, const void *buf, size_t n, off_t off);
int fsync(int fd);

/* Windows has no user numbers: files are root's, as on the old disks. */
static inline uid_t getuid(void) { return 0; }
static inline gid_t getgid(void) { return 0; }

/* The record locks filsys_dev.c takes.  Windows byte-range locks are
 * mandatory, so fcntl() below locks far past any image, where the lock only
 * says "open read-write" and stops no read. */
enum { F_GETLK = 5, F_SETLK = 6, F_RDLCK = 0, F_WRLCK = 1, F_UNLCK = 2 };
struct flock {
    short l_type, l_whence;
    off_t l_start, l_len;
};
int fcntl(int fd, int cmd, struct flock *lk);

/* The calls extract.filsys makes a tree with.  A directory descriptor stands
 * for the directory's path.  A name Windows would read as something else (a
 * '\\' or ':' inside it, a device such as NUL, a trailing dot) is refused with
 * EINVAL.  Links to names and FIFOs are not made: ENOSYS. */
enum { O_DIRECTORY = 0x100000, O_NOFOLLOW = 0x200000 };
enum { AT_FDCWD = -100, AT_SYMLINK_NOFOLLOW = 0x100 };
int openat(int dirfd, const char *name, int flags, ...);
int mkdirat(int dirfd, const char *name, mode_t mode);
int linkat(int olddirfd, const char *old, int newdirfd, const char *name, int flags);
int symlinkat(const char *target, int dirfd, const char *name);
int mkfifoat(int dirfd, const char *name, mode_t mode);
int fchown(int fd, uid_t uid, gid_t gid);
int fchownat(int dirfd, const char *name, uid_t uid, gid_t gid, int flags);
int fchmod(int fd, mode_t mode);
int futimens(int fd, const struct timespec t[2]);
int utimensat(int dirfd, const char *name, const struct timespec t[2], int flags);

/* The absolute form of a path, in memory to free(); a bare drive, "X:", is
 * left as it is. */
char *realpath(const char *path, char *resolved);

/* A raw disk's size and sector size, or -1. */
int filsys_win_disk(int fd, uint64_t *size, uint32_t *sect);

#endif /* FILSYS_WIN_POSIX_H */
