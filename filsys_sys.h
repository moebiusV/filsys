/* filsys_sys.h - the system headers the engine uses, in one place.
 *
 * The engine (the files a kernel build compiles: the edition codecs, the
 * allocators, the directory formats, blocktree, byteorder, filsys.c and
 * filsys_format.c) and its headers include this, never a system header of
 * their own.  What they take from the system is small: the fixed-width
 * integer types, size_t and NULL, the E* error numbers, the S_IF* mode bits,
 * off_t/ssize_t/uid_t/gid_t/mode_t, memcpy/memset/memcmp/strlen/strcmp/
 * strchr, snprintf, and vsnprintf for fsck's report.  Everything else (files,
 * locks, the clock, memory) reaches the engine through its seams:
 * filsys_host_* (filsys_common.h), filsys_now and filsys_alloc
 * (filsys_engine.h).
 *
 * A kernel has those few things under other names, so the one test below
 * picks the OpenBSD kernel's headers when _KERNEL is defined, Linux's when
 * __KERNEL__ is (each kernel's own build defines it) and libc's otherwise.  It is the engine's only
 * conditional include (docs/native-drivers.md).
 *
 * SPDX-License-Identifier: ISC */
#ifndef FILSYS_SYS_H
#define FILSYS_SYS_H

/* filsys_say(): a message about a volume, formed as printf forms it, to its
 * report sink; nothing while the volume is quiet.  Declared in each arm below,
 * because OpenBSD's kernel calls its format kprintf. */
struct filsys_edition;

#ifdef _KERNEL
#include <sys/param.h>      /* the types, NULL */
#include <sys/systm.h>      /* printf, snprintf, memcpy; libkern's mem and str */
#include <sys/errno.h>
#include <sys/stat.h>       /* S_IF* */
#include <sys/stdarg.h>
#include <sys/stdint.h>     /* the fixed-width types and their limits */
void filsys_say(struct filsys_edition *fs, const char *fmt, ...)
    __attribute__((__format__(__kprintf__, 2, 3)));
#elif defined(__KERNEL__)
#include <linux/errno.h>
#include <linux/kernel.h>   /* snprintf */
#include <linux/limits.h>
#include <linux/stdarg.h>
#include <linux/stat.h>     /* S_IF* */
#include <linux/string.h>
#include <linux/types.h>    /* the fixed-width types, uid_t, off_t, NULL */
/* libc's names for limits Linux calls by others. */
enum { INT16_MAX = S16_MAX, INT32_MAX = S32_MAX, INT32_MIN = S32_MIN,
       ENOTSUP = EOPNOTSUPP };
static const int64_t INT64_MIN = S64_MIN;
static const int64_t INT64_MAX = S64_MAX;
static const uint32_t UINT32_MAX = U32_MAX;
static const uint64_t UINT64_MAX = U64_MAX;
void filsys_say(struct filsys_edition *fs, const char *fmt, ...)
    __attribute__((__format__(__printf__, 2, 3)));
#else
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
void filsys_say(struct filsys_edition *fs, const char *fmt, ...)
    __attribute__((__format__(__printf__, 2, 3)));
#ifdef _WIN32
/* mingw-w64 lacks these; its own file-type bits have the Unix values. */
typedef unsigned int uid_t;
typedef unsigned int gid_t;
enum { S_IFLNK = 0120000, S_IFSOCK = 0140000,
       S_ISUID = 04000, S_ISGID = 02000, S_ISVTX = 01000 };
/* A number mingw-w64's <errno.h> leaves free. */
enum { ESTALE = 151 };
static inline int S_ISLNK(unsigned m) { return (m & 0170000) == S_IFLNK; }
/* Device numbers as the old disks have them, and utimensat's two markers. */
static inline unsigned major(unsigned d) { return d >> 8; }
static inline unsigned minor(unsigned d) { return d & 0xff; }
static inline unsigned makedev(unsigned hi, unsigned lo) { return hi << 8 | (lo & 0xff); }
enum { UTIME_NOW = 0x3fffffff, UTIME_OMIT = 0x3ffffffe };
#endif
#endif

/* Division of a 64-bit number by a 32-bit one.  A 32-bit kernel may have no
 * library routine behind "/" and "%" on 64 bits, so on a 32-bit machine the
 * engine does it with 32-bit divisions: 16 bits at a time for a small divisor,
 * else by shifting and subtracting.  Shifts are by constants only, which the
 * compiler does inline. */
static inline unsigned long long filsys_div_32(unsigned long long n, uint32_t d)
{
    uint32_t hi = (uint32_t)(n >> 32), lo = (uint32_t)n;
    if (!hi)
        return lo / d;
    uint32_t qh = hi / d, r = hi % d, ql = 0;
    if (d <= 0xffff) {
        uint32_t t = r << 16 | lo >> 16;
        ql = t / d << 16;
        t = t % d << 16 | (lo & 0xffff);
        ql |= t / d;
    } else {
        for (int i = 0; i < 32; i++) {
            uint32_t carry = r >> 31;
            r = r << 1 | lo >> 31;
            lo <<= 1;
            ql <<= 1;
            if (carry || r >= d) {
                r -= d;
                ql |= 1;
            }
        }
    }
    return (unsigned long long)qh << 32 | ql;
}

static inline unsigned long long filsys_div(unsigned long long n, uint32_t d)
{
#if defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ >= 8
    return n / d;
#else
    return filsys_div_32(n, d);
#endif
}
static inline uint32_t filsys_mod(unsigned long long n, uint32_t d)
{
    return (uint32_t)(n - filsys_div(n, d) * d);
}

#endif /* FILSYS_SYS_H */
