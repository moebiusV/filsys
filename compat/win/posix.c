/* posix.c - see posix.h.
 *
 * SPDX-License-Identifier: ISC */
#include "posix.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <winioctl.h>

/* Images are bytes: no file is opened in text mode. */
__attribute__((constructor)) static void binary_files(void) {
    _set_fmode(_O_BINARY);
}

static HANDLE handle_of(int fd) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE)
        errno = EBADF;
    return h;
}

static void at(OVERLAPPED *o, uint64_t off) {
    ZeroMemory(o, sizeof *o);
    o->Offset = (DWORD)off;
    o->OffsetHigh = (DWORD)(off >> 32);
}

/* A raw disk refuses a part of a sector with ERROR_INVALID_PARAMETER, which
 * filsys_pread takes (as EINVAL) to mean "go through whole sectors". */
static ssize_t fail(DWORD err) {
    errno = err == ERROR_INVALID_PARAMETER ? EINVAL
          : err == ERROR_DISK_FULL ? ENOSPC
          : err == ERROR_ACCESS_DENIED ? EACCES
          : EIO;
    return -1;
}

ssize_t pread(int fd, void *buf, size_t n, off_t off) {
    HANDLE h = handle_of(fd);
    OVERLAPPED o;
    DWORD got = 0;
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    at(&o, (uint64_t)off);
    if (!ReadFile(h, buf, n > 0x40000000 ? 0x40000000 : (DWORD)n, &got, &o))
        return GetLastError() == ERROR_HANDLE_EOF ? 0 : fail(GetLastError());
    return (ssize_t)got;
}

ssize_t pwrite(int fd, const void *buf, size_t n, off_t off) {
    HANDLE h = handle_of(fd);
    OVERLAPPED o;
    DWORD put = 0;
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    at(&o, (uint64_t)off);
    if (!WriteFile(h, buf, n > 0x40000000 ? 0x40000000 : (DWORD)n, &put, &o))
        return fail(GetLastError());
    return (ssize_t)put;
}

/* mingw's ftruncate64 (what ftruncate is with 64-bit off_t) first asks the
 * free space, and refused every image under Wine: ask the runtime to do it. */
int ftruncate64(int fd, off64_t len) {
    int e = _chsize_s(fd, len);
    if (!e)
        return 0;
    errno = e;
    return -1;
}

int fsync(int fd) {
    return _commit(fd);
}

int fcntl(int fd, int cmd, struct flock *lk) {
    HANDLE h = handle_of(fd);
    OVERLAPPED o;
    uint64_t len = lk->l_len ? (uint64_t)lk->l_len : UINT64_C(1) << 60;
    DWORD how = LOCKFILE_FAIL_IMMEDIATELY | LOCKFILE_EXCLUSIVE_LOCK;
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    at(&o, (UINT64_C(1) << 62) + (uint64_t)lk->l_start);
    if (!LockFileEx(h, how, 0, (DWORD)len, (DWORD)(len >> 32), &o)) {
        if (cmd == F_GETLK)
            return 0;               /* l_type stays F_WRLCK: someone has it */
        errno = EAGAIN;
        return -1;
    }
    if (cmd == F_GETLK) {
        UnlockFileEx(h, 0, (DWORD)len, (DWORD)(len >> 32), &o);
        lk->l_type = F_UNLCK;
    }
    return 0;
}

int filsys_win_disk(int fd, uint64_t *size, uint32_t *sect) {
    HANDLE h = handle_of(fd);
    GET_LENGTH_INFORMATION len;
    DISK_GEOMETRY geo;
    DWORD got;
    if (h == INVALID_HANDLE_VALUE ||
        !DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &len,
                         sizeof len, &got, NULL) ||
        !DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY, NULL, 0, &geo,
                         sizeof geo, &got, NULL) || !geo.BytesPerSector)
        return -1;
    *size = (uint64_t)len.Length.QuadPart;
    *sect = geo.BytesPerSector;
    return 0;
}

/* ---- directory descriptors and the *at calls ----------------------------- */

enum { NFD = 2048, PATHLEN = 4200 };
static char *dir_of[NFD];       /* the path a directory descriptor stands for */

static void forget(int fd) {
    if (fd >= 0 && fd < NFD) {
        free(dir_of[fd]);
        dir_of[fd] = NULL;
    }
}

/* Is the n-byte component c an ordinary file name here? */
static int name_ok(const char *c, size_t n) {
    static const char *const dev[] = { "CON", "PRN", "AUX", "NUL", "COM", "LPT" };
    if (!n || c[n - 1] == '.' || c[n - 1] == ' ')
        return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)c[i] < 32 || strchr("\\:*?\"<>|", c[i]))
            return 0;
    size_t stem = 0;
    while (stem < n && c[stem] != '.')
        stem++;
    while (stem && c[stem - 1] == ' ')
        stem--;
    for (size_t i = 0; i < sizeof dev / sizeof *dev; i++) {
        size_t want = i < 4 ? 3 : 4;
        if (stem == want && !_strnicmp(c, dev[i], 3) &&
            (i < 4 || isdigit((unsigned char)c[3])))
            return 0;
    }
    return 1;
}

/* The path of `name` below dirfd into out.  With a descriptor, every component
 * of name must be an ordinary file name, so nothing leads elsewhere. */
static int path_at(int dirfd, const char *name, char out[PATHLEN]) {
    int n;
    if (dirfd == AT_FDCWD) {
        n = snprintf(out, PATHLEN, "%s", name);
    } else {
        if (dirfd < 0 || dirfd >= NFD || !dir_of[dirfd]) {
            errno = EBADF;
            return -1;
        }
        for (const char *c = name;; ) {
            size_t len = strcspn(c, "/");
            if (!name_ok(c, len)) {
                errno = EINVAL;
                return -1;
            }
            if (!c[len])
                break;
            c += len + 1;
        }
        n = snprintf(out, PATHLEN, "%s/%s", dir_of[dirfd], name);
    }
    if (n < 0 || n >= PATHLEN) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

int openat(int dirfd, const char *name, int flags, ...) {
    char p[PATHLEN];
    if (path_at(dirfd, name, p))
        return -1;
    if (flags & O_DIRECTORY) {
        DWORD a = GetFileAttributesA(p);
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) ||
            (a & FILE_ATTRIBUTE_REPARSE_POINT)) {
            errno = ENOTDIR;
            return -1;
        }
        int fd = open("NUL", O_RDONLY);
        if (fd < 0)
            return -1;
        if (fd >= NFD || !(forget(fd), dir_of[fd] = strdup(p))) {
            close(fd);
            errno = EMFILE;
            return -1;
        }
        return fd;
    }
    va_list ap;
    va_start(ap, flags);
    int mode = (flags & O_CREAT) ? va_arg(ap, int) : 0;
    va_end(ap);
    (void)mode;
    int fd = open(p, (flags & ~O_NOFOLLOW) | O_BINARY, _S_IREAD | _S_IWRITE);
    forget(fd);
    return fd;
}

int mkdirat(int dirfd, const char *name, mode_t mode) {
    char p[PATHLEN];
    (void)mode;
    return path_at(dirfd, name, p) ? -1 : mkdir(p);
}

int linkat(int olddirfd, const char *old, int newdirfd, const char *name, int flags) {
    char from[PATHLEN], to[PATHLEN];
    (void)flags;
    if (path_at(olddirfd, old, from) || path_at(newdirfd, name, to))
        return -1;
    if (!CreateHardLinkA(to, from, NULL)) {
        errno = EIO;
        return -1;
    }
    return 0;
}

int symlinkat(const char *target, int dirfd, const char *name) {
    (void)target;
    (void)dirfd;
    (void)name;
    errno = ENOSYS;
    return -1;
}

int mkfifoat(int dirfd, const char *name, mode_t mode) {
    (void)dirfd;
    (void)name;
    (void)mode;
    errno = ENOSYS;
    return -1;
}

int fchown(int fd, uid_t uid, gid_t gid) {
    (void)fd;
    (void)uid;
    (void)gid;
    errno = EPERM;
    return -1;
}

int fchownat(int dirfd, const char *name, uid_t uid, gid_t gid, int flags) {
    (void)name;
    (void)flags;
    return fchown(dirfd, uid, gid);
}

/* Windows keeps no Unix mode; a file stays writable. */
int fchmod(int fd, mode_t mode) {
    (void)fd;
    (void)mode;
    return 0;
}

static FILETIME filetime(const struct timespec *t) {
    uint64_t v = ((uint64_t)t->tv_sec + 11644473600u) * 10000000u +
                 (uint64_t)t->tv_nsec / 100u;
    FILETIME f = { (DWORD)v, (DWORD)(v >> 32) };
    return f;
}

static int set_times(HANDLE h, const struct timespec t[2]) {
    FILETIME a = filetime(&t[0]), m = filetime(&t[1]);
    if (!SetFileTime(h, NULL, &a, &m)) {
        errno = EIO;
        return -1;
    }
    return 0;
}

static int path_times(const char *p, const struct timespec t[2]) {
    HANDLE h = CreateFileA(p, FILE_WRITE_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        errno = EIO;
        return -1;
    }
    int rc = set_times(h, t);
    CloseHandle(h);
    return rc;
}

int futimens(int fd, const struct timespec t[2]) {
    if (fd >= 0 && fd < NFD && dir_of[fd])
        return path_times(dir_of[fd], t);
    HANDLE h = handle_of(fd);
    return h == INVALID_HANDLE_VALUE ? -1 : set_times(h, t);
}

int utimensat(int dirfd, const char *name, const struct timespec t[2], int flags) {
    char p[PATHLEN];
    (void)flags;
    return path_at(dirfd, name, p) ? -1 : path_times(p, t);
}

char *realpath(const char *path, char *resolved)
{
    if (path[0] && path[1] == ':' && !path[2])
        return strdup(path);
    return _fullpath(resolved, path, resolved ? MAX_PATH : 0);
}
