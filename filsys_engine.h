/* filsys_engine.h - the POSIX-free engine surface.
 *
 * The on-disk types and edition selectors, shared by the engine and every
 * frontend.  This header is deliberately free of <sys/stat.h>, <sys/statvfs.h>,
 * <time.h> and <unistd.h>, so a kernel driver (or a plan9/QNX server) can
 * compile against the engine with only <stdint.h> and <stddef.h>.  The
 * POSIX-typed userspace API (path resolution, struct stat/statvfs filling, and
 * the mutating calls) lives in filsys.h, which includes this header.
 *
 * SPDX-License-Identifier: ISC
 */
#ifndef FILSYS_ENGINE_H
#define FILSYS_ENGINE_H

#include "filsys_sys.h"

/* Edition selectors passed to filsys_open(). */
enum {
    FILSYS_PDP7 = 0,   /* the PDP-7 filesystem (predates V1) */
    FILSYS_V1   = 1,
    FILSYS_V6   = 6,
    FILSYS_V7   = 7,
    FILSYS_V8   = 8,    /* Eighth Edition: V7 inode/dir, V8-family superblock, 1K list / 4K bitmap */
    FILSYS_V9   = 9,    /* Ninth Edition: Sun-3 port, 8K blocks, big-endian */
    FILSYS_V10  = 10,   /* Tenth Edition: V8-family + S_flag + out-of-superblock bitmap */
    FILSYS_32V  = 32,
    FILSYS_COHERENT = 33, /* Coherent (Mark Williams): V7-family, middle-endian, NICFREE=64 */
    FILSYS_XENIX = 34,   /* Xenix (SCO): V7-family, little-endian 2-byte, NICFREE=100 */
    FILSYS_BSD29 = 35,   /* 2.9BSD: V7 inode, 1024-byte blocks, 4 direct + 3 indirect */
    FILSYS_BSD211 = 36,   /* 2.11BSD: 32-bit-address inode, variable 63-char dirs */
    FILSYS_SYSIII = 37,   /* System III s5fs: VAX (little-endian, 4-byte-aligned) by default; -o arch=pdp11 for the packed PDP-11 form */
    FILSYS_SVR2   = 38,   /* System V Release 2/3 s5fs: 4-byte-aligned by default (2-byte on 68k/pdp11); byte order from magic or -o arch */
    FILSYS_SVR4   = 39,   /* System V Release 4 s5fs: 4-byte-aligned + s_state at 500; byte order from magic or -o arch */
    FILSYS_BSD41 = 41,   /* 3BSD to 4.1BSD: 32V's superblock, 1024-byte blocks */
    FILSYS_UFS1  = 42,   /* Berkeley FFS, 4.2BSD and 4.4BSD forms */
    FILSYS_UFS2  = 43,   /* Berkeley FFS with 64-bit addresses and 256-byte inodes */
    FILSYS_RETROBSD = 44, /* RetroBSD (2.11BSD on PIC32): little-endian, 32-bit inode numbers and ids */
    FILSYS_UNIX   = 40    /* not a format: autodetect across every edition (a -v mode) */
};

/* One row of the edition name table (defined in filsys_format.c): the canonical
 * "-v" spelling, its alternates, and the FILSYS_* selector.  The tools and the
 * test matrix resolve and list editions through this table rather than their own
 * strcmp chains, so the spellings live in one place and cannot drift. */
typedef struct {
    int         edition;           /* FILSYS_* selector */
    const char *name;              /* canonical spelling: "pdp7", "v1", ... */
    const char *const *aliases;    /* NULL-terminated alternates: "0", "p7", ... */
} filsys_format_t;

/* Decoded inode -- one shape for every edition (V1, V6, V7/32V, PDP-7).  Each
 * backend decodes its own on-disk inode (V1/V6 32 bytes, V7 64 bytes, PDP-7
 * 12 words) field-by-field into this struct.  mode is 32 bits so PDP-7's
 * 18-bit flag word fits (V1/V6/V7 modes are only 16 bits). */
/* A block number in the engine: wide enough for any volume filsys may open,
 * whatever the width the format stores on disk. */
typedef unsigned long long filsys_bno_t;

/* Address slots in an inode: the Fast File System has 12 direct and 3
 * indirect; the other formats use the first 13 or fewer. */
enum { FILSYS_NADDR = 15 };

/* Room for the longest entry name of any edition and its NUL. */
enum { FILSYS_NAMEBUF = 256 };

typedef struct {
    uint32_t ino;
    uint32_t mode;               /* on-disk mode bits (edition-specific type) */
    int32_t  nlink;
    uint32_t uid;
    uint32_t gid;
    uint32_t flags;             /* BSD's chflags bits (UFS); 0 elsewhere */
    uint64_t size;               /* bytes */
    filsys_bno_t addr[FILSYS_NADDR]; /* block numbers (device number in addr[0]) */
    int64_t atime, mtime, ctime;     /* seconds since 1970 */
    int64_t birthtime;               /* UFS2's creation time; 0 elsewhere */
    uint32_t atime_nsec, mtime_nsec, ctime_nsec, birthtime_nsec; /* UFS */
} filsys_inode_t;

/* Directory iterator handle.  Stack-allocate and pass to filsys_dir_seek; the
 * state (including its chunk buffer) is heap-owned and freed by
 * filsys_dir_release.  Opaque: only the dir_* functions read it. */
typedef struct {
    void *state;
} filsys_iter_t;

typedef struct filsys filsys_t;  /* opaque */

/* Where a volume's messages go (the checker's report, a warning): `text` is
 * one line with its newline, and is not kept by the engine after the call. */
typedef void (*filsys_report_t)(void *arg, const char *text);

/* Geometry overrides (the V8-family's `-o` options).  All zero/-1/NULL means
 * "use the edition's default".  Applies only to the V8/V9/V10 editions. */
typedef struct {
    uint32_t    blocksize;      /* 0 = edition default (1024/4096/8192) */
    int         freemap;        /* -1 = derive; else a FILSYS_FREEMAP_* value */
    char        *byteorder;      /* "le"/"be", or NULL = edition default (owned) */
} filsys_geom_t;

/* filsys_geom_t.freemap values: the V8-family free-space representation. */
enum {
    FILSYS_FREEMAP_LIST   = 0,  /* free list */
    FILSYS_FREEMAP_BITMAP = 1,  /* in-superblock bitmap */
    FILSYS_FREEMAP_BIGMAP = 2,  /* out-of-superblock bitmap (V10 only) */
};

/* Confidence of a format probe result: how a detection was made.  MAGIC means
 * a superblock magic word matched (byte order resolved by the word); STRUCTURAL
 * means a full structural validation passed (free-list/bitmap, root inode) with
 * no magic; HEURISTIC is a weaker, partial match. */
typedef enum {
    FILSYS_PROBE_NONE = 0,
    FILSYS_PROBE_STRUCTURAL,
    FILSYS_PROBE_MAGIC,
} filsys_probe_conf_t;

enum { FILSYS_CANDIDATES = 24 };    /* more readings than any volume has */

/* The result of filsys_detect(): a resolved edition and its geometry. */
typedef struct {
    int         edition;      /* FILSYS_* selector (never FILSYS_UNIX) */
    uint32_t    blocksize;    /* 0 = edition default */
    int         freemap;      /* -1 = derive; else a FILSYS_FREEMAP_* value */
    const char *byteorder;    /* "le"/"be", or NULL = edition default */
    const char *packing;      /* PDP-7 word container codec name, or NULL */
    filsys_probe_conf_t conf; /* how the winning probe matched */
    const char *note;         /* what the probe knew besides: the form, and for
                               * UFS whose newfs it was; static, or NULL */
    char        marks[352];   /* UFS: the tells that named whose it was */
    /* what it was narrowed down to, where more than one is left */
    int         editions[FILSYS_CANDIDATES];  /* FILSYS_*, `edition` among them */
    int         neditions;    /* 0 when a filter chose */
    uint8_t     systems;      /* UFS: bits 1 << filsys_flavor_t */
    const char *arch;         /* the arch this reading is opened with, or NULL */
    int         tie;          /* filsys_survey: FILSYS_TIE_*, or -1 */
    int         differs;      /* and: a file reads differently in the editions tied */
    uint8_t     label_system; /* UFS: single filsys_flavor_t set only by label/MBR type */
    uint8_t     bitmap;       /* 1 = free space is a bitmap, 0 = free list */
    uint8_t     readonly;     /* 1 = readable only, not writable */
    uint32_t    isize;        /* i-list size in blocks (findfs report) */
    filsys_bno_t fsize;       /* volume size in blocks (findfs report) */
    uint32_t    segs;         /* free-list segments followed (findfs report) */
    const char *class_name;   /* equivalence-class label for reporting */
} filsys_detect_t;

/* The editions `d` was narrowed down to, as "v7|sysiii"; returns how many. */
struct filsys_io;
int filsys_detect_editions(const filsys_detect_t *d, char *buf, size_t n);
/* Why the last search turned down its near misses, or "": for verbose use. */
const char *filsys_detect_near_misses(void);
/* Every reading some probe accepts, up to `max`; returns how many. */
int filsys_detect_all_via(filsys_detect_t *c, int max, const struct filsys_io *io,
                          int fd, void *io_state, uint64_t imgsize,
                          uint64_t offset, uint64_t size);

/* How the editions that fit a volume differ, when more than one does. */
enum {
    FILSYS_TIE_NONE  = 0,  /* only one fits */
    FILSYS_TIE_MODES = 1,  /* V8, V10, V9: written alike, one mode bit read two ways */
    FILSYS_TIE_SUPER = 2,  /* V7 or 32V, and System III: superblocks written differently */
};

/* How the readings c[0..n) differ: a FILSYS_TIE_*, with *why naming them when
 * there is a tie, or -1 when no one of them may stand for the rest. */
int filsys_detect_tie(const filsys_detect_t *c, int n, const char **why);

/* The chflags bits that are enforced, the owner's and the superuser's
 * (sys/stat.h: UF_IMMUTABLE and SF_IMMUTABLE, UF_APPEND and SF_APPEND). */
enum { FILSYS_FL_IMMUTABLE = 0x00020002, FILSYS_FL_APPEND = 0x00040004 };

/* One file's attributes as plain integers, the POSIX-free stand-in for struct
 * stat.  A frontend fills its own type from this (struct stat for FUSE, struct
 * vattr for a kernel).  rdev is the raw on-disk device word, and rdev_major and
 * rdev_minor what the system that wrote the volume reads in it, for the
 * frontend's own makedev; bytes is the allocated byte count so the frontend converts to 512-byte st_blocks units. */
typedef struct {
    uint32_t ino;
    uint32_t mode;      /* POSIX mode: type bits + permissions */
    uint32_t nlink;
    uint32_t uid, gid;  /* the mounting user */
    uint64_t size;
    uint64_t rdev;      /* raw device word, 0 if not a device */
    int64_t atime, mtime, ctime;
    int64_t birthtime;  /* 0 where the format keeps none */
    uint32_t atime_nsec, mtime_nsec, ctime_nsec, birthtime_nsec;
    uint32_t blksize;
    uint64_t bytes;     /* allocated bytes (holes not counted) */
    uint32_t rdev_major, rdev_minor;    /* rdev, taken apart */
    uint32_t flags;     /* BSD's chflags bits, FILSYS_FL_*; 0 elsewhere */
} filsys_stat_t;

/* Plain-integer filesystem totals, the POSIX-free stand-in for struct statvfs.
 * The frontend fills its own type from this (struct statvfs for FUSE, struct
 * statfs for a kernel).  bsize doubles as frsize; bavail equals bfree here
 * (every frontend treats the mounting user as privileged). */
typedef struct {
    uint64_t bsize;    /* filesystem block size (f_bsize / f_frsize) */
    uint64_t blocks;   /* total blocks */
    uint64_t bfree;    /* free blocks */
    uint64_t bavail;   /* free blocks available to a non-root user */
    uint64_t files;    /* total inodes */
    uint64_t ffree;    /* free inodes */
    uint32_t namemax;  /* longest filename */
} filsys_statfs_t;

/* ---- allocation seam ------------------------------------------------------
 *
 * The engine calls filsys_alloc/filsys_free directly; which arm supplies them
 * is a build/link choice, not a runtime vtable (the userspace arm is
 * malloc/calloc/free).  kind lets a kernel arm route the fixed-size hot kinds
 * to pool(9) and the rest to km_alloc(..., kd_nowait) without the engine
 * learning pools exist.  filsys_free carries the size because km_free(9)
 * requires it. */
typedef enum {
    FILSYS_AL_MOUNT,    /* filsys_edition_t + its right-sized caches */
    FILSYS_AL_BLOCK,    /* one logical block */
    FILSYS_AL_BLKLIST,  /* blocktree's growable block vector */
    FILSYS_AL_SCRATCH,  /* short-lived, variable */
} filsys_alloc_kind_t;

void *filsys_alloc(filsys_alloc_kind_t kind, size_t n, int zero);
void  filsys_free(filsys_alloc_kind_t kind, void *p, size_t n);

/* ---- the clock ------------------------------------------------------------
 * The time the engine stamps on inodes and superblocks, in seconds since
 * 1970.  Supplied, like the allocator, by the build: time(3) in userspace
 * (filsys_alloc_user.c), the kernel's clock in a kernel. */
int64_t filsys_now(void);

/* The same clock with the nanoseconds past the second, for the formats that
 * keep them. */
int64_t filsys_clock(uint32_t *nsec);

/* A time as an unsigned 32-bit field holds it: the nearest end of its range
 * for one it cannot, never the low bits of the number. */
static inline uint32_t filsys_time32(int64_t t) {
    return t < 0 ? 0 : t > 0xffffffffll ? 0xffffffffu : (uint32_t)t;
}
/* A random number for an inode's first generation, or 0 where the host has
 * none to give; supplied beside the clock. */
uint32_t filsys_random(void);

/* Text handed back by pointer (a reason, a list of names): a buffer of
 * FILSYS_TEXT_LEN bytes for each use.  Userspace gives each thread its own,
 * so that one thread's message is not another's; a kernel has one, and its
 * driver lets one mount at a time form and print a message. */
typedef enum {
    FILSYS_TEXT_TIE, FILSYS_TEXT_GEOM, FILSYS_TEXT_SNIFF, FILSYS_TEXT_ARCH,
    FILSYS_TEXT_USAGE, FILSYS_TEXT_MISMATCH, FILSYS_TEXT_NEAR,
    FILSYS_TEXT_ALIKE, FILSYS_TEXT_COUNT
} filsys_text_t;
enum { FILSYS_TEXT_LEN = 512 };
char *filsys_text(filsys_text_t which);

#endif /* FILSYS_ENGINE_H */
