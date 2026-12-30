/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* ffsfs.c - the Berkeley Fast File System, UFS1: superblock, cylinder-group
 * arithmetic, inodes, block I/O and open.  Allocation is alloc_ffs.c's.
 *
 * Writing needs the 4.4BSD form of cylinder group, a volume closed cleanly,
 * and no feature this code would break (journals, check hashes, snapshots).
 *
 * Both inode forms are read: 4.2BSD's (also 4.3BSD and SunOS), with 16-bit
 * owners, and 4.4BSD's, with 32-bit owners, typed directory entries and short
 * symlinks held in the inode.  The superblock's fs_inodefmt says which.  The
 * byte order is the one the magic number reads in.  Block addresses count
 * fragments; a block is `frag` of them. */
#include "filsys_sys.h"

#include "filsys_ops.h"
#include "check.h"
#include "ffs.h"

enum {
    FFS_SBOFF  = 8192,          /* byte offset of the superblock */
    FFS_SBMAX = 65536,          /* the most fs_sbsize a hash is made over */
    FFS_SBREAD = 1536,          /* sectors holding the fields used here */
    /* Solaris's fs_state, which its byte orders keep in different places, and
     * what it adds up to with fs_time (illumos ufs_fs.h, FSOKAY) */
    SB_SUNSTATE_LE = 132, SB_SUNSTATE_BE = 1336, SB_SUNLOGBNO = 1324, SB_SUNROLLED = 4, FFS_NEED_ROLL = 2, FFS_FSOKAY = 0x7c269d38,
    FFS_DINODE = 256,           /* room for the larger of the inode forms */
    FFS_SECTOR = 512,
};

/* Superblock field offsets. */
enum {
    SB_SBLKNO = 8, SB_DBLKNO = 20, SB_IBLKNO = 16, SB_CGOFFSET = 24, SB_CGMASK = 28,
    SB_TIME = 32, SB_SIZE = 36, SB_DSIZE = 40, SB_NCG = 44, SB_BSIZE = 48,
    SB_FSIZE = 52, SB_FRAG = 56, SB_FSBTODB = 100, SB_MINFREE = 60, SB_INOPB = 120,
    SB_IPG = 184, SB_FPG = 188, SB_NBFREE = 196, SB_NIFREE = 200,
    SB_NFFREE = 204, SB_MAXSYMLINKLEN = 1320, SB_INODEFMT = 1324,
    SB_CBLKNO = 12, SB_NDIR = 192, SB_CSADDR = 152, SB_CSSIZE = 156,
    SB_CGSIZE = 160, SB_FMOD = 208, SB_CLEAN = 209, SB_OLDFLAGS = 211,
    SB_JOURNAL_VERSION = 864, SB_JOURNAL_LOCATION = 865, SB_JOURNALLOCS = 872,
    SB_CSTOTAL64 = 1008, SB_TIME64 = 1072, SB_SNAPINUM = 1116,
    SB_NSNAP = 20, SB_CONTIGSUMSIZE = 1316, SB_MAXCONTIG = 88,
    SB_FSID = 144,
    SB_AVGFILESIZE = 1196, SB_AVGFPDIR = 1200,  /* FreeBSD 4.5 and later */
    SB_POSTBLFORMAT = 1356,
    SB_FLAGS_OBSD = 1308,       /* OpenBSD's fs_flags */
    SB_FLAGS_BSD = 1312,        /* FreeBSD's and NetBSD's fs_flags */
    SB_CKHASH = 1304, SB_SBSIZE = 104, DI2_CKHASH = 244,
    SB_METACKHASH = 1308,       /* FreeBSD's fs_metackhash, where OpenBSD has its flags */
    SB_SBLOCKACTUALLOC = 992,   /* FreeBSD's byte offset of this superblock */
    SB_PROVIDERSIZE = 872,      /* FreeBSD's size of the provider (NetBSD: journal places) */
    SB_INTERLEAVE_U2 = 136, SB_NRPOS = 1360, SB_MINFREE_ = 60,
    SB_FBSD_MTIME = 1208,       /* FreeBSD's time of the last mount */
    SB_MAXBSIZE = 860,          /* FreeBSD's mark that it keeps the later fields */
    SB_SBLOCKLOC = 1000, SB_SIZE64 = 1080, SB_DSIZE64 = 1088, SB_CSADDR64 = 1096,
    OLDFLAGS_UPDATED = 0x80,    /* the later fields are kept too */
    /* fs_flags bits, by the system that wrote the volume (their fs.h):
     * those that do not stop writing are unclean (checked by fs_clean), soft
     * updates, ACLs, multilabel, updated, trim, NFSv4 ACLs (FreeBSD: 0x100) */
    FLAGS_COMMON = 0x01 | 0x02 | 0x10 | 0x20 | 0x80 | 0x400,
    FLAGS_FBSD_MORE = 0x100 | 0x1000000,        /* NFSv4 ACLs, indexed directories */
    FLAGS_NBSD_MORE = 0x800,                    /* NFSv4 ACLs */
    FLAGS_NEEDSFSCK = 0x04,     /* fsck may open it; writing clears it */
    FLAGS_SUJ = 0x08, FLAGS_GJOURNAL = 0x40,    /* FreeBSD's journals */
    FLAGS_UNCLEAN = 0x01,
    FLAGS_SOFTDEP_OLD = 0x02,   /* FreeBSD 3 and 4: FS_DOSOFTDEP */
    FLAGS_WAPBL = 0x100, FLAGS_QUOTA2 = 0x200, /* NetBSD's log and quotas */
    SB_NSPF = 124, SB_NPSECT = 132, SB_INTERLEAVE = 136, SB_TRACKSKEW = 140,
    SB_NSECT = 168, SB_SPC = 172, SB_CPG = 180,
    SB_MAGIC = FFS_MAGIC_OFF - FFS_SBOFF,
    FFS_MAXCG = 1 << 20,        /* 16 MB of group summaries */
};

/* Inode field offsets that are the same in both forms, and 4.2BSD's owners. */
enum {
    DI_MODE = 0, DI_NLINK = 2, DI_UID16 = 4, DI_GID16 = 6,
    DI1_DIRDEPTH = 4, DI2_DIRDEPTH = 240,      /* FreeBSD's di_dirdepth */
    DI2_BLKSIZE = 12, DI2_BTIME = 56, DI2_BIRTHNS = 76, DI2_EXTSIZE = 92,
    DI2_EXTB = 96, NXADDR = 2,
};

/* Where the rest is, in UFS1's inode (128 bytes) and UFS2's (256). */
struct diform {
    uint8_t size, atime, mtime, ctime, atimens, mtimens, ctimens, blocks, gen;
    uint8_t db, uid, gid;
    uint8_t flags;      /* chflags (4.4BSD on) */
};
static const struct diform di1 = {
    .size = 8, .atime = 16, .mtime = 24, .ctime = 32, .atimens = 20,
    .mtimens = 28, .ctimens = 36, .blocks = 104, .gen = 108, .db = 40,
    .uid = 112, .gid = 116, .flags = 100,
};
static const struct diform di2 = {
    .size = 16, .atime = 32, .mtime = 40, .ctime = 48, .atimens = 68,
    .mtimens = 64, .ctimens = 72, .blocks = 24, .gen = 80, .db = 112,
    .uid = 4, .gid = 8, .flags = 88,
};
static const struct diform *dif(const filsys_edition_t *fs) {
    return fs->ffs.ufs2 ? &di2 : &di1;
}

/* crc32c (Castagnoli, reflected 0x82f63b78), the way FreeBSD's calculate_crc32c
 * runs it for its check hashes: started from all ones, and the result is NOT
 * inverted at the end (checked against the hashes on FreeBSD 14.5's volumes). */
uint32_t ffs_crc32c(uint32_t crc, const uint8_t *p, size_t n) {
    static const uint32_t nib[16] = {
        0x00000000, 0x105ec76f, 0x20bd8ede, 0x30e349b1, 0x417b1dbc, 0x5125dad3,
        0x61c69362, 0x7198540d, 0x82f63b78, 0x92a8fc17, 0xa24bb5a6, 0xb21572c9,
        0xc38d26c4, 0xd3d3e1ab, 0xe330a81a, 0xf36e6f75,
    };
    while (n--) {
        crc ^= *p++;
        crc = (crc >> 4) ^ nib[crc & 15];
        crc = (crc >> 4) ^ nib[crc & 15];
    }
    return crc;
}

/* Which of FreeBSD's check hashes does this volume keep (CK_*)?  Only
 * FreeBSD's UFS2 has them: OpenBSD keeps its flags in the same place. */
static uint32_t ffs_ckkept(const ffs_state *f, const byte_order_ops_t *bo) {
    /* without FreeBSD's flag its kernel holds the hashes to be stale */
    if (!f->ufs2 || !(f->format & (1u << FILSYS_FLAVOR_FREEBSD)) || !f->sb ||
        !(bo->get32(f->sb + SB_FLAGS_BSD) & FLAGS_METACKHASH))
        return 0;
    return bo->get32(f->sb + SB_METACKHASH);
}

uint32_t ffs_ckhash_kept(const filsys_edition_t *fs) {
    return ffs_ckkept(&fs->ffs, fs->desc.bo);
}

/* A 64-bit field: two words in the volume's byte order, which also orders
 * them.  (4.2BSD's quad on the VAX and the big-endian ports reads the same.) */
static uint64_t get64(const byte_order_ops_t *bo, const uint8_t *p) {
    uint64_t a = bo->get32(p), b = bo->get32(p + 4);
    return bo == &bo_be ? a << 32 | b : b << 32 | a;
}

static void put64(const byte_order_ops_t *bo, uint8_t *p, uint64_t v) {
    bo->put32(p, bo == &bo_be ? (uint32_t)(v >> 32) : (uint32_t)v);
    bo->put32(p + 4, bo == &bo_be ? (uint32_t)v : (uint32_t)(v >> 32));
}

/* UFS2 keeps 64 bits of signed seconds, UFS1 32 bits.  FreeBSD (since 13.5 and
 * 14.3) and DragonFly read UFS1's as unsigned, NetBSD, OpenBSD, Solaris and the
 * older systems as signed: signed only where no system that reads them
 * unsigned may have made the volume. */
static int ufs1_signed(const filsys_edition_t *fs) {
    const unsigned sgn = 1u << FILSYS_FLAVOR_OPENBSD | 1u << FILSYS_FLAVOR_NETBSD |
                         1u << FILSYS_FLAVOR_FREEBSD22 | 1u << FILSYS_FLAVOR_FREEBSD45;
    return fs->ffs.oldcg || fs->ffs.solaris ||
           (fs->ffs.maybe && !(fs->ffs.maybe & ~sgn));
}

/* Each keeps its nanoseconds beside the seconds; Solaris counts microseconds
 * there, and the forms before 4.4BSD have only spare room. */
static int64_t get_time(const filsys_edition_t *fs, const uint8_t *di, int at) {
    if (fs->ffs.ufs2)
        return (int64_t)get64(fs->desc.bo, di + at);
    uint32_t v = fs->desc.bo->get32(di + at);
    return ufs1_signed(fs) ? (int64_t)(int32_t)v : (int64_t)v;
}

static uint32_t get_nsec(const filsys_edition_t *fs, const uint8_t *di, int at) {
    if (fs->ffs.oldcg)
        return 0;
    uint32_t v = fs->desc.bo->get32(di + at);
    if (fs->ffs.solaris)
        return v < 1000000u ? v * 1000u : 0;
    return v < 1000000000u ? v : 0;
}

static void put_time(const filsys_edition_t *fs, uint8_t *di, int at, int nsat,
                     int64_t t, uint32_t nsec) {
    if (!fs->ffs.ufs2 && ufs1_signed(fs))
        t = t < INT32_MIN ? INT32_MIN : t > INT32_MAX ? INT32_MAX : t;
    else if (!fs->ffs.ufs2)
        t = filsys_time32(t);
    if (fs->ffs.oldcg)
        nsec = 0;
    else if (fs->ffs.solaris)
        nsec -= nsec % 1000u;
    if (get_time(fs, di, at) == t && get_nsec(fs, di, nsat) == nsec)
        return;
    if (fs->ffs.ufs2)
        put64(fs->desc.bo, di + at, (uint64_t)t);
    else
        fs->desc.bo->put32(di + at, (uint32_t)t);
    fs->desc.bo->put32(di + nsat, fs->ffs.solaris ? nsec / 1000u : nsec);
}

uint32_t ffs_time_grain(const filsys_edition_t *fs) {
    return fs->ffs.oldcg ? 1000000000u : fs->ffs.solaris ? 1000u : 1u;
}

void ffs_time_limits(const filsys_edition_t *fs, int64_t *min, int64_t *max,
                     uint32_t *gran) {
    const int sgn = !fs->ffs.ufs2 && ufs1_signed(fs);
    *min = fs->ffs.ufs2 ? INT64_MIN : sgn ? INT32_MIN : 0;
    *max = fs->ffs.ufs2 ? INT64_MAX : sgn ? INT32_MAX : 0xffffffffll;
    *gran = ffs_time_grain(fs);
}

/* Is `w` the volume's magic, or its extended-attribute twin? */
static int ffs_magic_is(uint32_t w, uint32_t magic) {
    return w == magic || (magic == FFS_UFS2_MAGIC && w == FFS_UFS2EA_MAGIC);
}

/* NetBSD's logging file system (WAPBL) keeps its journal in an inode of the
 * volume that no directory names: the superblock says version 1, location
 * "in the file system" and the inode number.  The inode must exist, be a
 * regular file and have one link, or it is not taken for a journal. */
static void ffs_find_journal(filsys_edition_t *fs, const uint8_t *sb) {
    const byte_order_ops_t *bo = fs->desc.bo;
    fs->desc.hiddenino = 0;
    if (sb[SB_JOURNAL_VERSION] != 1 || sb[SB_JOURNAL_LOCATION] != 2)
        return;
    uint64_t ino = get64(bo, sb + SB_JOURNALLOCS + 8 * 3);
    filsys_inode_t ip;
    if (ino < 3 || ino > fs->maxino || fs->desc.ops->inode->read_inode(fs, (uint32_t)ino, &ip))
        return;
    if ((ip.mode & fs->desc.ifmt) == fs->desc.ifreg && ip.nlink == 1)
        fs->desc.hiddenino = (uint32_t)ino;
}

/* ---- whose volume it is --------------------------------------------------
 *
 * Every BSD's newfs, and its kernel when it mounts, leaves marks in the
 * superblock and the groups that the others do not.  Each mark found is a
 * "tell": it names the systems that write it, and the verdict is the systems
 * every tell allows.  A tell is entered only where the sources of the
 * systems (their sys/ufs/ffs/fs.h and sbin/newfs/mkfs.c) and volumes made and
 * mounted by FreeBSD 15 (and GhostBSD, HardenedBSD, MidnightBSD), NetBSD 11,
 * OpenBSD 8 and DragonFly 6.4 agree on it; tools/judge/TELLS lists each with
 * the line that writes it.  The verdict says who last WROTE the volume, not
 * who made it: a system that only mounts a volume leaves the marks as they
 * were, and one that mounts it writing adds its own.
 *
 * Where two systems have different fields at one place (fs_flags is at 1308
 * in OpenBSD's struct fs and at 1312 in FreeBSD's and NetBSD's; 864..888 are
 * FreeBSD's unrefs, provider size and metadata space and NetBSD's journal),
 * the value is a tell only for the systems whose field it can be. */
enum {
    FLM_44 = 1 << FILSYS_FLAVOR_44BSD, FLM_OB = 1 << FILSYS_FLAVOR_OPENBSD,
    FLM_NB = 1 << FILSYS_FLAVOR_NETBSD, FLM_FB = 1 << FILSYS_FLAVOR_FREEBSD,
    FLM_F2 = 1 << FILSYS_FLAVOR_FREEBSD22,
    FLM_F4 = 1 << FILSYS_FLAVOR_FREEBSD45,      /* and DragonFly */
    FLM_OLDFB = FLM_F2 | FLM_F4,                /* FreeBSD 2.2 to 4.11 */
    FLM_ALL = FLM_44 | FLM_OB | FLM_NB | FLM_FB | FLM_F2 | FLM_F4,
    FLM_NEW = FLM_OB | FLM_NB | FLM_FB,         /* not the plain 4.4BSD form */
    FLM_NOTFB = FLM_44 | FLM_OB | FLM_NB | FLM_F2 | FLM_F4,  /* not FreeBSD 5 or later */
    FFS_NTELL = 24,
    CG_OLD_NCYL = 16, CG_NCLUSTERBLKS = 112, CG_PEEK = 120,
    CG_INITEDIBLK = 120, CG_DEEP = 124,     /* UFS2: the inodes ever written */
};

typedef struct {
    const char *name;
    uint8_t     allow;          /* the systems that write it, FLM_* */
} ffs_tell;

typedef struct {
    ffs_tell t[FFS_NTELL];
    int      n;
    uint8_t  allow;             /* the systems every tell allows */
    int      flavor;            /* who probably made it, a filsys_flavor_t */
    uint8_t  format;            /* the systems whose format it can be: what
                                 * writing goes by */
    uint8_t  maybe;             /* the systems that may have made it */
    int      conflict;          /* the tells allow no system at all */
    int      ambiguous;         /* the tells allow more than one */
} ffs_verdict;

/* What is read outside the superblock: the cylinder count in the last
 * group's header and the cluster blocks in the first group's; -1 if unknown. */
typedef struct {
    int last_ncyl;
    int clusters;
    int root;                   /* ROOT_* */
    int gens, gens_high;        /* non-zero generation numbers; those >= 2^31 */
    /* found by walking the tree (ffs_walk) */
    int depth_ok, depth_bad;    /* directories whose stored depth is, is not, theirs */
    int born;                   /* UFS2 creation times with nanoseconds */
    int hash_ok;                /* inode check hashes that verify */
    /* found by reading every group */
    int backup_allow;           /* FLM_* every backup superblock allows; 0: unread */
} ffs_cgmarks;

/* What newfs leaves in the root.  Both are read only where they are there:
 * a kernel that writes the root sets its times, and .snap can be removed. */
enum {
    ROOT_SNAP = 1,              /* FreeBSD's .snap, of group operator */
    ROOT_NOTIMES = 2,           /* a UFS1 root without times: NetBSD's */
    ROOT_PEEK = 1024,           /* group 0's first inodes: 2 and 3 are in them */
    ROOT_DIRPEEK = 512,
    ROOT_BUF = ROOT_PEEK + 1024,           /* too much for a kernel's stack */
    GID_OPERATOR = 5,
    /* the inodes sampled for their generation numbers, used or not */
    GEN_PEEK = 16384, GEN_ENOUGH = 64     /* a piece of an inode table */
};

static void ffs_add_tell(ffs_verdict *v, const char *name, unsigned allow) {
    if (v->n < FFS_NTELL) {
        v->t[v->n].name = name;
        v->t[v->n].allow = (uint8_t)allow;
        v->n++;
    }
    v->allow &= (uint8_t)allow;
}

/* A tell of the format: something a writer must honour, so that it narrows the
 * systems whose rules writing keeps, and not only the guess at who made it. */
static void ffs_add_format(ffs_verdict *v, const char *name, unsigned allow) {
    ffs_add_tell(v, name, allow);
    v->format &= (uint8_t)allow;
}

/* The one name for a set of systems that the volume works the same for: the
 * parent of them where it is among them.  FreeBSD is that for the newer forms,
 * UFS2 and the moved flags being its own. */
static int mask_flavor(unsigned m) {
    if (m & FLM_44)
        return FILSYS_FLAVOR_44BSD;
    if (m & (1u << FILSYS_FLAVOR_FREEBSD))
        return FILSYS_FLAVOR_FREEBSD;
    for (int fl = FILSYS_FLAVOR_44BSD; fl <= FILSYS_FLAVOR_FREEBSD45; fl++)
        if (m & (1u << fl))
            return fl;
    return FILSYS_FLAVOR_NONE;
}

/* A Solaris volume: its fs_state goes with fs_time, and no BSD keeps such a
 * pair there (one has its sectors per track).  The two add up to FSOKAY, or,
 * on a volume marked bad, fs_state is the negative of what would (illumos
 * ufs_sbwrite). */
static int ffs_solaris(const uint8_t *sb, const byte_order_ops_t *bo, int ufs2) {
    uint32_t state = bo->get32(sb + (bo == &bo_le ? SB_SUNSTATE_LE : SB_SUNSTATE_BE));
    uint32_t good = (uint32_t)FFS_FSOKAY - bo->get32(sb + SB_TIME);
    return !ufs2 && (state == good || state == 0 - good);
}

enum {
    T_NZ = 0, T_Z = 1, T_EQ = 2, T_GT = 3, T_BITSET = 4, T_BITCLR = 5,
    T_UFS1 = 1, T_UFS2 = 2, T_BOTH = 3,
};

struct ffs_sb_tell {
    uint16_t off;
    uint8_t width, scope, op, is_format, allow;
    uint32_t val;
    const char *name;
};

/* The marks read even where nothing after the old fields can be: the loop over
 * these runs before the old-form return.  Width 2 is two bytes as they lie on
 * the disk, the same in either byte order. */
static const struct ffs_sb_tell ffs_sb_early[] = {
    /* NetBSD's own */
    { SB_MAGIC,          4, T_BOTH, T_EQ,     1, FLM_NB,                FFS_UFS2EA_MAGIC, "extended-attribute magic" },
    /* NetBSD's log: fs_journal_version 1, in a place 1 or 2 (not FreeBSD's
     * fs_unrefs, whose second byte is zero unless it counts to 256) */
    { SB_JOURNAL_VERSION,2, T_BOTH, T_EQ,     1, FLM_NB,                          0x0101, "fs_journal_version" },
    { SB_JOURNAL_VERSION,2, T_BOTH, T_EQ,     1, FLM_NB,                          0x0102, "fs_journal_version" },
    /* The old inodes, which OpenBSD's newfs(8) calls "4.3BSD format":
     * fs_inodefmt -1 (and fs_maxsymlinklen 0, symlinks never in the inode).
     * This is what OpenBSD's fsck calls "Format of filesystem is too old"
     * (sbin/fsck_ffs/setup.c: fs_inodefmt < FS_44INODEFMT), and what newfs -O 0
     * makes in OpenBSD (to 7.4), NetBSD and DragonFly; FreeBSD's newfs makes
     * only 4.4BSD inodes and its fsck refuses these in the same words, so no
     * FreeBSD volume has it */
    { SB_INODEFMT,       4, T_UFS1, T_EQ,     1, FLM_NOTFB,                  0xffffffffu, "fs_inodefmt -1 (43bsd)" },
    /* NetBSD's -O 0 fills the fields after the old ones with -1, in 4.2BSD's
     * groups and in the 4.4BSD form alike: nothing after it can be read */
    { SB_MAXBSIZE,       4, T_BOTH, T_EQ,     1, FLM_NB,                     0xffffffffu, "fs_maxbsize -1" },
};

static const struct ffs_sb_tell ffs_sb_tells[] = {
    /* FreeBSD's mount time and superblock location; neither of the others writes them */
    { SB_FBSD_MTIME,     4, T_BOTH, T_NZ,     1, FLM_FB,                               0, "fs_mtime" },
    { SB_SBLOCKACTUALLOC,8, T_BOTH, T_NZ,     1, FLM_FB,                               0, "fs_sblockactualloc" },
    /* UFS2 superblock tells */
    { SB_INODEFMT,       4, T_UFS2, T_EQ,     0, FLM_FB,                               0, "fs_old_inodefmt 0" },
    { SB_INODEFMT,       4, T_UFS2, T_EQ,     0, FLM_OB | FLM_NB,                      2, "fs_old_inodefmt 2" },
    { SB_MAXBSIZE,       4, T_UFS2, T_Z,      0, FLM_OB,                               0, "fs_maxbsize 0" },
    { SB_MAXBSIZE,       4, T_UFS2, T_NZ,     0, FLM_FB | FLM_NB,                      0, "fs_maxbsize set" },
    { SB_OLDFLAGS,       1, T_UFS2, T_BITSET, 1, FLM_FB | FLM_NB,       OLDFLAGS_UPDATED, "fs_old_flags updated" },
    { SB_CPG,            4, T_UFS2, T_EQ,     0, FLM_OB,                               1, "fs_cpg 1" },
    { SB_POSTBLFORMAT,   4, T_UFS2, T_EQ,     0, FLM_OB,                               1, "fs_postblformat 1" },
    { SB_NRPOS,          4, T_UFS2, T_EQ,     0, FLM_OB,                               1, "fs_nrpos 1" },
    { SB_INTERLEAVE_U2,  4, T_UFS2, T_EQ,     0, FLM_OB,                               1, "fs_interleave 1" },
    /* UFS1 superblock tells */
    { SB_MAXBSIZE,       4, T_UFS1, T_Z,      0, FLM_44 | FLM_OB | FLM_OLDFB,          0, "fs_maxbsize 0" },
    { SB_MAXBSIZE,       4, T_UFS1, T_NZ,     0, FLM_NEW,                              0, "fs_maxbsize set" },
    { SB_OLDFLAGS,       1, T_UFS1, T_BITSET, 1, FLM_NEW,               OLDFLAGS_UPDATED, "fs_old_flags updated" },
    { SB_OLDFLAGS,       1, T_UFS1, T_BITCLR, 0, FLM_NOTFB,             OLDFLAGS_UPDATED, "fs_old_flags clear" },
    { SB_CPG,            4, T_UFS1, T_GT,     1, FLM_44 | FLM_OLDFB,                   1, "fs_cpg over 1" },
    /* Shared UFS1/UFS2 tells */
    { SB_PROVIDERSIZE,   8, T_BOTH, T_NZ,     0, FLM_FB | FLM_NB,                      0, "fs_providersize" },
    { SB_CONTIGSUMSIZE,  4, T_BOTH, T_NZ,     0, FLM_44 | FLM_FB | FLM_NB | FLM_OLDFB, 0, "fs_contigsumsize" },
};

static void ffs_apply_sb_tells(const struct ffs_sb_tell *tab, size_t n,
                               const uint8_t *sb, const byte_order_ops_t *bo,
                               int ufs2, ffs_verdict *v) {
    unsigned scope = ufs2 ? T_UFS2 : T_UFS1;
    for (size_t i = 0; i < n; i++) {
        const struct ffs_sb_tell *t = &tab[i];
        if (!(t->scope & scope))
            continue;
        uint64_t val = t->width == 1 ? sb[t->off]
                     : t->width == 2 ? ((uint64_t)sb[t->off] << 8 | sb[t->off + 1])
                     : t->width == 4 ? bo->get32(sb + t->off)
                     : ((uint64_t)bo->get32(sb + t->off) |
                        ((uint64_t)bo->get32(sb + t->off + 4) << 32));
        int hit = 0;
        switch (t->op) {
        case T_NZ:     hit = val != 0; break;
        case T_Z:      hit = val == 0; break;
        case T_EQ:     hit = val == t->val; break;
        case T_GT:     hit = val > t->val; break;
        case T_BITSET: hit = (val & t->val) != 0; break;
        case T_BITCLR: hit = (val & t->val) == 0; break;
        }
        if (hit) {
            if (t->is_format)
                ffs_add_format(v, t->name, t->allow);
            else
                ffs_add_tell(v, t->name, t->allow);
        }
    }
}

/* The tells of the superblock `sb` (read in `bo`) and of the groups `cg`. */
static void ffs_classify(const uint8_t *sb, const byte_order_ops_t *bo, int ufs2,
                         int oldcg, const ffs_cgmarks *cg, ffs_verdict *v) {
    memset(v, 0, sizeof *v);
    if (ffs_solaris(sb, bo, ufs2)) {
        v->flavor = FILSYS_FLAVOR_NONE;
        return;
    }
    v->allow = FLM_ALL;
    v->format = ufs2 ? FLM_NEW : FLM_ALL;   /* UFS2 is none of the older ones' */
    uint32_t maxbsize = bo->get32(sb + SB_MAXBSIZE);
    uint32_t contig = bo->get32(sb + SB_CONTIGSUMSIZE);
    uint32_t cpg = bo->get32(sb + SB_CPG);
    ffs_apply_sb_tells(ffs_sb_early,
                       sizeof ffs_sb_early / sizeof ffs_sb_early[0], sb, bo, ufs2, v);
    if (oldcg || maxbsize == 0xffffffffu) {
        if (!v->format)
            v->format = FLM_ALL;
        v->flavor = v->n ? mask_flavor(v->allow) : FILSYS_FLAVOR_NONE;
        v->maybe = v->allow;
        return;
    }
    ffs_apply_sb_tells(ffs_sb_tells,
                       sizeof ffs_sb_tells / sizeof ffs_sb_tells[0], sb, bo, ufs2, v);
    if (ufs2) {
        uint32_t ck = bo->get32(sb + SB_METACKHASH);
        /* OpenBSD's flags are here too (0x01, 0x02, 0x04, 0x80): the value is
         * FreeBSD's if it has a bit OpenBSD does not, or if FreeBSD's flags
         * say hashes are kept.  OpenBSD has its fsck's time there, which is
         * larger than any of those flags */
        uint32_t fl = bo->get32(sb + SB_FLAGS_BSD);
        if (ck && ck <= 0x1f && ((ck & CK_OTHERS) || (fl < 0x10000000u && (fl & FLAGS_METACKHASH))))
            ffs_add_format(v, "fs_metackhash", FLM_FB);
    } else if (cpg == 1 && cg->last_ncyl == 1) {
        /* the cylinder count of the last group: newfs of FreeBSD and NetBSD
         * (updated) count the whole of it, OpenBSD's leaves 0 */
        ffs_add_tell(v, "last group counts a cylinder", FLM_44 | FLM_FB | FLM_NB | FLM_OLDFB);
    }
    if (cg->clusters > 0)
        ffs_add_tell(v, "cluster blocks in group 0", FLM_44 | FLM_FB | FLM_NB | FLM_OLDFB);
    /* 4.4BSD-Lite2's newfs writes no identifier; DragonFly's, FreeBSD 2.2's and
     * the later ones do.  mkfs.filsys writes one too, whatever the system,
     * whose second half is made from the first: that one says nothing */
    uint32_t id0 = bo->get32(sb + SB_FSID), id1 = bo->get32(sb + SB_FSID + 4);
    if (!ufs2 && (id0 || id1) && id1 != (uint32_t)(id0 * 2654435761u))
        ffs_add_tell(v, "an fs_id that mkfs.filsys did not make", FLM_NEW | FLM_OLDFB);
    if (cg->root & ROOT_SNAP)
        ffs_add_tell(v, "a .snap directory of group operator in the root", FLM_FB);
    if (cg->root & ROOT_NOTIMES)
        ffs_add_tell(v, "no times on the root directory", FLM_NB);
    /* OpenBSD's newfs fixes fs_maxcontig at 1 and so makes no clusters; the
     * others make them for any block under 64K.  As their newfs -a 1 would
     * do the same, this only chooses among what the other tells allow. */
    if (!ufs2 && !contig && bo->get32(sb + SB_MAXCONTIG) == 1 &&
        bo->get32(sb + SB_BSIZE) < 65536u && (v->allow & (FLM_44 | FLM_OB))) {
        /* FreeBSD 2.2's newfs makes none in blocks of 32K either */
        unsigned f2 = bo->get32(sb + SB_BSIZE) >= 32768u ? FLM_F2 : 0;
        ffs_add_tell(v, "no clusters (fs_maxcontig 1)", FLM_44 | FLM_OB | f2);
    }
    /* Generation numbers: FreeBSD and OpenBSD draw all 32 bits, NetBSD (and
     * 4.4BSD and DragonFly) never the top one.  Many without it choose only
     * among what is allowed: filsys itself counts them up from 1. */
    if (cg->gens_high)
        ffs_add_tell(v, "inode generation numbers of 32 bits", FLM_OB | FLM_FB);
    else if (cg->gens >= GEN_ENOUGH && (v->allow & (FLM_44 | FLM_NB | FLM_OLDFB)))
        ffs_add_tell(v, "inode generation numbers of 31 bits", FLM_44 | FLM_NB | FLM_OLDFB);
    /* FreeBSD 4.5 added the expected file size and files to a directory:
     * its newfs writes them and its kernel fills them in when it mounts.
     * This only chooses between the two old FreeBSD forms, or rules 4.4BSD's
     * plain form out; it never leaves no system */
    if (!ufs2 && (v->allow & FLM_OLDFB)) {
        if (bo->get32(sb + SB_AVGFILESIZE) && bo->get32(sb + SB_AVGFPDIR)) {
            if (v->allow & FLM_F4)
                ffs_add_tell(v, "directory averages", FLM_ALL & ~(FLM_44 | FLM_F2));
        } else if (v->allow & FLM_F2) {
            ffs_add_tell(v, "no directory averages", FLM_ALL & ~FLM_F4);
        }
    }
    /* what the walk of the tree found.  Only what is there counts: a volume
     * without it may be anyone's */
    if (cg->depth_ok && !cg->depth_bad)         /* FreeBSD 13.3 on */
        ffs_add_format(v, "directory depths", FLM_FB);
    if (cg->hash_ok)                            /* FreeBSD 13 on */
        ffs_add_format(v, "inode check hashes that verify", FLM_FB);
    if (cg->born)       /* FreeBSD 5 and NetBSD 2 on; writing here sets whole seconds */
        ffs_add_tell(v, "creation times with nanoseconds", FLM_FB | FLM_NB);
    /* The backup superblocks are newfs's, which mounts and use leave alone:
     * among the systems the volume allows, they say which made it.  A guess
     * at who, not a mark of the format writing must keep */
    if ((v->allow & cg->backup_allow) && (v->allow & cg->backup_allow) != v->allow)
        ffs_add_tell(v, "the backup superblocks, as newfs left them",
                     (unsigned)cg->backup_allow);
    /* the verdict: the one system left; else the most tells; of those left
     * the plain 4.4BSD form if nothing rules it out, then OpenBSD, NetBSD,
     * FreeBSD */
    unsigned a = v->allow;
    if (!a) {
        int best = 0, bestn = -1;
        for (int fl = FILSYS_FLAVOR_44BSD; fl <= FILSYS_FLAVOR_FREEBSD45; fl++) {
            int n = 0;
            for (int i = 0; i < v->n; i++)
                n += (v->t[i].allow >> fl) & 1;
            if (n > bestn)
                bestn = n, best = fl;
        }
        v->conflict = 1;
        v->flavor = mask_flavor(1u << best);
        v->maybe = FLM_ALL;
        v->format = FLM_ALL;
        v->ambiguous = 1;
        return;
    }
    v->flavor = mask_flavor(a);
    v->maybe = (uint8_t)a;
    if (!v->format)         /* marks of two formats: keep everyone's rules */
        v->format = FLM_ALL;
    v->ambiguous = (a & (a - 1)) != 0;
}

static void put_s(char *buf, size_t n, size_t *len, const char *s) {
    while (*s && *len + 1 < n)
        buf[(*len)++] = *s++;
    buf[*len] = 0;
}

/* The names -T and system= take, by filsys_flavor_t. */
static const char *const system_names[] = { "", "44bsd", "openbsd", "netbsd",
                                            "freebsd", "freebsd22", "freebsd45" };

int ffs_system_by_name(const char *name) {
    for (int fl = FILSYS_FLAVOR_44BSD; fl <= FILSYS_FLAVOR_FREEBSD45; fl++)
        if (!strcmp(name, system_names[fl]))
            return fl;
    return -1;
}

const char *ffs_system_name(int flavor) {
    return flavor >= FILSYS_FLAVOR_44BSD && flavor <= FILSYS_FLAVOR_FREEBSD45
               ? system_names[flavor] : NULL;
}

int ffs_systems_text(unsigned mask, char *buf, size_t n) {
    size_t len = 0;
    int count = 0;
    if (n)
        buf[0] = 0;
    for (int fl = FILSYS_FLAVOR_44BSD; fl <= FILSYS_FLAVOR_FREEBSD45; fl++)
        if (mask & (1u << fl)) {
            if (count++)
                put_s(buf, n, &len, "|");
            put_s(buf, n, &len, system_names[fl]);
        }
    return count;
}

static const char *flavor_text(int fl) {
    static const char *const nm[] = { "", "4.4BSD", "OpenBSD", "NetBSD", "FreeBSD",
                                      "FreeBSD 2.2", "FreeBSD 4.5" };
    return fl >= 0 && fl <= FILSYS_FLAVOR_FREEBSD45 ? nm[fl] : "";
}

/* The verdict and its tells as text: "FreeBSD: fs_mtime (FreeBSD), ..." */
static void ffs_verdict_text(const ffs_verdict *v, char *buf, size_t n) {
    size_t len = 0;
    if (n)
        buf[0] = 0;
    put_s(buf, n, &len, flavor_text(v->flavor));
    if (v->conflict)
        put_s(buf, n, &len, " (the tells disagree)");
    else if (v->ambiguous)
        put_s(buf, n, &len, " (taken from several the tells allow)");
    /* tells that allow the same systems share one list of them */
    int groups = 0;
    for (int i = 0; i < v->n; i++) {
        int k = 0;
        while (k < i && v->t[k].allow != v->t[i].allow)
            k++;
        if (k < i)
            continue;
        for (int j = i; j < v->n; j++) {
            if (v->t[j].allow != v->t[i].allow)
                continue;
            put_s(buf, n, &len, j != i ? ", " : groups ? "; " : ": ");
            put_s(buf, n, &len, v->t[j].name);
        }
        put_s(buf, n, &len, " [");
        /* the shorter list: the systems allowed, or those ruled out */
        unsigned allow = v->t[i].allow & FLM_ALL, set = allow;
        int count = 0;
        for (int fl = FILSYS_FLAVOR_44BSD; fl <= FILSYS_FLAVOR_FREEBSD45; fl++)
            count += (allow >> fl) & 1;
        if (count > 3 && allow != FLM_ALL) {
            set = FLM_ALL & ~allow;
            put_s(buf, n, &len, "not ");
        }
        int first = 1;
        for (int fl = FILSYS_FLAVOR_44BSD; fl <= FILSYS_FLAVOR_FREEBSD45; fl++)
            if (set & (1u << fl)) {
                if (!first)
                    put_s(buf, n, &len, "/");
                put_s(buf, n, &len, flavor_text(fl));
                first = 0;
            }
        put_s(buf, n, &len, "]");
        groups++;
    }
}

/* The name: who it was made by, or the parent of those it may have been. */
static const char *ffs_note(const ffs_state *f, int flavor) {
    static const char *const note[4][7] = {
        { "4.2BSD form", "4.2BSD form", "4.2BSD form", "4.2BSD form, NetBSD", "4.2BSD form",
          "4.2BSD form", "4.2BSD form" },
        { "4.4BSD form", "4.4BSD form, 44bsd", "4.4BSD form, OpenBSD",
          "4.4BSD form, NetBSD", "4.4BSD form, FreeBSD",
          "4.4BSD form, FreeBSD 2.2 to 4.4",
          "4.4BSD form, FreeBSD 4.5 or DragonFly" },
        { "64-bit addresses", "64-bit addresses", "64-bit addresses, OpenBSD",
          "64-bit addresses, NetBSD", "64-bit addresses, FreeBSD", "64-bit addresses",
          "64-bit addresses" },
        /* 43bsd: the old inodes in 4.4BSD's groups, as newfs -O 0 makes them in OpenBSD, NetBSD and DragonFly */
        { "43bsd form", "43bsd form, 44bsd", "43bsd form, OpenBSD", "43bsd form, NetBSD", "43bsd form",
          "43bsd form, FreeBSD 2.2 to 4.4",
          "43bsd form, FreeBSD 4.5 or DragonFly" },
    };
    return note[f->ufs2 ? 2 : f->newfmt ? 1 : f->oldcg ? 0 : 3][flavor];
}

const char *ffs_note_of(const filsys_edition_t *fs) {
    return ffs_note(&fs->ffs, fs->ffs.flavor);
}

/* The marks outside the superblock, from the headers of the first group
 * `h0` and the last `hl` (CG_PEEK bytes each, NULL if unread). */
static void ffs_cgmarks_of(const ffs_state *f, const byte_order_ops_t *bo,
                           const uint8_t *h0, const uint8_t *hl, ffs_cgmarks *m) {
    memset(m, 0, sizeof *m);    /* the walk and the root add to it */
    m->last_ncyl = hl && !f->ufs2 && !f->oldcg ? (int)bo->get16(hl + CG_OLD_NCYL) : -1;
    m->clusters = h0 && !f->oldcg ? (int)bo->get32(h0 + CG_NCLUSTERBLKS) : -1;
    m->root = 0;
    m->gens = m->gens_high = 0;
}

static void ffs_genmarks(const ffs_state *f, const byte_order_ops_t *bo,
                         const uint8_t *tab, size_t n, ffs_cgmarks *m) {
    int at = f->ufs2 ? di2.gen : di1.gen;
    for (size_t i = 0; i + f->dinosize <= n; i += f->dinosize) {
        uint32_t gen = bo->get32(tab + i + at);
        m->gens += gen != 0;
        /* set in both byte orders: NetBSD's newfs -B leaves some numbers in
         * its own order, where their top bit is clear */
        m->gens_high += (gen & 0x80000080u) == 0x80000080u;
    }
}

/* The fragment of the root directory's first block, from the first inodes
 * `ino` (ROOT_PEEK bytes), or 0 if inode 2 is not a directory within `size`. */
static uint64_t ffs_root_dir_at(const ffs_state *f, const byte_order_ops_t *bo,
                                const uint8_t *ino, uint64_t size) {
    const uint8_t *di = ino + FFS_ROOTINO * f->dinosize;
    if (f->oldcg || (bo->get16(di + DI_MODE) & 0170000) != 0040000)
        return 0;
    uint64_t at = f->ufs2 ? get64(bo, di + di2.db) : bo->get32(di + di1.db);
    return at < size ? at : 0;
}

/* The ROOT_* marks of the first inodes `ino` and the root's first directory
 * block `dir` (ROOT_DIRPEEK bytes, NULL if unread). */
static int ffs_rootmarks(const ffs_state *f, const byte_order_ops_t *bo,
                         const uint8_t *ino, const uint8_t *dir) {
    const uint8_t *root = ino + FFS_ROOTINO * f->dinosize;
    int marks = 0;
    if (f->oldcg || (bo->get16(root + DI_MODE) & 0170000) != 0040000)
        return 0;
    if (!f->ufs2) {   /* atime, mtime and ctime, with their nanoseconds */
        int i = di1.atime;
        while (i < di1.ctimens + 4 && !root[i])
            i++;
        if (i == di1.ctimens + 4)
            marks |= ROOT_NOTIMES;
    }
    for (uint32_t at = 0; dir && at + 8 <= ROOT_DIRPEEK; ) {
        const uint8_t *e = dir + at;
        uint32_t n = bo->get32(e), len = bo->get16(e + 4);
        if (len < 8 || len > ROOT_DIRPEEK - at)
            break;
        /* the name follows 8 bytes of header, its end a NUL */
        if (len >= 14 && !memcmp(e + 8, ".snap", 6) && n > FFS_ROOTINO &&
            n < ROOT_PEEK / f->dinosize) {
            const uint8_t *di = ino + n * f->dinosize;
            if ((bo->get16(di + DI_MODE) & 0170000) == 0040000 &&
                bo->get32(di + (f->ufs2 ? di2.gid : di1.gid)) == GID_OPERATOR)
                marks |= ROOT_SNAP;
        }
        at += len;
    }
    return marks;
}

/* How a volume's superblock `sb` is judged, with the text of the tells in
 * `text` (n bytes) if that is not NULL. */
static int ffs_judge(const ffs_state *f, const byte_order_ops_t *bo, const uint8_t *sb,
                     const ffs_cgmarks *m, char *text, size_t n, uint8_t *format,
                     uint8_t *maybe) {
    ffs_verdict *v = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *v, 1);
    if (!v) {       /* nothing known: every system's rules, none named */
        if (text && n)
            text[0] = 0;
        if (format)
            *format = FLM_ALL;
        if (maybe)
            *maybe = FLM_ALL;
        return FILSYS_FLAVOR_NONE;
    }
    ffs_classify(sb, bo, f->ufs2, f->oldcg, m, v);
    if (text)
        ffs_verdict_text(v, text, n);
    if (format)
        *format = v->format;
    if (maybe)
        *maybe = v->maybe;
    int flavor = v->flavor;
    filsys_free(FILSYS_AL_SCRATCH, v, sizeof *v);
    return flavor;
}

/* The tells of an open volume, as text. */
int ffs_marks_text(const filsys_edition_t *fs, char *buf, size_t n) {
    ffs_cgmarks m = { fs->ffs.last_ncyl, fs->ffs.cg0_clusters, fs->ffs.root_marks,
                      fs->ffs.gens, fs->ffs.gens_high, fs->ffs.depth_ok,
                      fs->ffs.depth_bad, fs->ffs.born, fs->ffs.hash_ok,
                      fs->ffs.backup_allow };
    if (!fs->ffs.sb)
        return -1;
    ffs_judge(&fs->ffs, fs->desc.bo, fs->ffs.sb, &m, buf, n, NULL, NULL);
    return 0;
}

int ffs_flavor_of(const filsys_edition_t *fs) {
    return fs->ffs.flavor;
}

/* The user's choice among the systems a volume cannot tell apart: it names
 * whose ways are followed from here on.  One the volume's format rules out is
 * refused.  -EINVAL: no such system; -EPERM: not this volume's. */
int ffs_choose_system(filsys_edition_t *fs, const char *name) {
    int fl = ffs_system_by_name(name);
    if (fl < 0)
        return -EINVAL;
    if (!(fs->ffs.format & (1u << fl)))
        return -EPERM;
    fs->ffs.flavor = (uint8_t)fl;
    fs->ffs.format = (uint8_t)(1u << fl);
    return 0;
}

static int power_of_2(uint32_t v) {
    return v && !(v & (v - 1));
}

/* Decode the superblock `sb` in byte order `bo` into `f`, and the block size
 * and size in fragments.  0, or -1 with *why. */
static int ffs_decode(const uint8_t *sb, const byte_order_ops_t *bo,
                      uint32_t magic, uint32_t sbloc, ffs_state *f,
                      uint32_t *bsize, filsys_bno_t *size, const char **why) {
    uint32_t (*get32)(const uint8_t *) = bo->get32;
    int u2 = magic == FFS_UFS2_MAGIC;
    if (get32(sb + SB_MAGIC) != magic && !(u2 && get32(sb + SB_MAGIC) == FFS_UFS2EA_MAGIC)) {
        *why = u2 ? "no UFS2 magic" : "no UFS1 magic";
        return -1;
    }
    if (u2 && get64(bo, sb + SB_SBLOCKLOC) != sbloc) {
        *why = "the superblock is not where it says it is";
        return -1;
    }
    memset(f, 0, sizeof *f);
    f->ufs2 = (uint8_t)u2;
    *bsize = get32(sb + SB_BSIZE);
    *size = u2 ? get64(bo, sb + SB_SIZE64) : get32(sb + SB_SIZE);
    f->fsize = get32(sb + SB_FSIZE);
    f->frag = get32(sb + SB_FRAG);
    f->sblkno = get32(sb + SB_SBLKNO);
    f->iblkno = get32(sb + SB_IBLKNO);
    f->dblkno = get32(sb + SB_DBLKNO);
    f->cgoffset = get32(sb + SB_CGOFFSET);
    f->cgmask = get32(sb + SB_CGMASK);
    f->ncg = get32(sb + SB_NCG);
    f->ipg = get32(sb + SB_IPG);
    f->fpg = get32(sb + SB_FPG);
    f->inopb = get32(sb + SB_INOPB);
    f->minfree = get32(sb + SB_MINFREE);
    f->cblkno = get32(sb + SB_CBLKNO);
    f->cgsize = get32(sb + SB_CGSIZE);
    f->cssize = get32(sb + SB_CSSIZE);
    if (u2) {
        f->dsize = get64(bo, sb + SB_DSIZE64);
        f->csaddr = get64(bo, sb + SB_CSADDR64);
        f->time = get64(bo, sb + SB_TIME64);
        f->ndir = get64(bo, sb + SB_CSTOTAL64);
        f->nbfree = get64(bo, sb + SB_CSTOTAL64 + 8);
        f->nifree = get64(bo, sb + SB_CSTOTAL64 + 16);
        f->nffree = get64(bo, sb + SB_CSTOTAL64 + 24);
    } else {
        f->dsize = get32(sb + SB_DSIZE);
        f->csaddr = get32(sb + SB_CSADDR);
        f->time = get32(sb + SB_TIME);
        f->ndir = get32(sb + SB_NDIR);
        f->nbfree = get32(sb + SB_NBFREE);
        f->nifree = get32(sb + SB_NIFREE);
        f->nffree = get32(sb + SB_NFFREE);
        /* A volume that has the later fields keeps its current totals there:
         * NetBSD leaves the old 32-bit copy as newfs wrote it. */
        if ((sb[SB_OLDFLAGS] & OLDFLAGS_UPDATED) &&
            (get64(bo, sb + SB_CSTOTAL64) | get64(bo, sb + SB_CSTOTAL64 + 8) |
             get64(bo, sb + SB_CSTOTAL64 + 16) | get64(bo, sb + SB_CSTOTAL64 + 24))) {
            f->ndir = get64(bo, sb + SB_CSTOTAL64);
            f->nbfree = get64(bo, sb + SB_CSTOTAL64 + 8);
            f->nifree = get64(bo, sb + SB_CSTOTAL64 + 16);
            f->nffree = get64(bo, sb + SB_CSTOTAL64 + 24);
        }
    }
    f->sbloc = sbloc;
    f->dinosize = u2 ? 256 : 128;
    f->contigsumsize = get32(sb + SB_CONTIGSUMSIZE);
    if (f->contigsumsize > 16)
        f->contigsumsize = 0;   /* a 4.2 volume has something else there */
    f->oldcg = !f->ufs2 && get32(sb + SB_POSTBLFORMAT) == 0xffffffffu;
    if (f->oldcg) {
        f->contigsumsize = 0;   /* in the midst of its rotation tables */
        f->nspf = get32(sb + SB_NSPF);
        f->npsect = get32(sb + SB_NPSECT);
        f->interleave = get32(sb + SB_INTERLEAVE);
        f->trackskew = get32(sb + SB_TRACKSKEW);
        f->nsect = get32(sb + SB_NSECT);
        f->spc = get32(sb + SB_SPC);
        f->cpg = get32(sb + SB_CPG);
    }
    f->newfmt = u2 || (!ffs_solaris(sb, bo, u2) && get32(sb + SB_INODEFMT) == 2);
    f->dirblk = 512;
    /* The old form counts di_blocks in device blocks, of fsize >> fs_fsbtodb
     * bytes: 512 on a VAX or a Sun, the drive's sector on a NeXT volume (2048
     * on its CDs), whose DIRBLKSIZ is then no less than 1024.  The 4.4BSD form
     * counts 512 bytes whatever the drive's sector. */
    f->devshift = 0;
    if (!f->newfmt) {
        uint32_t shift = get32(sb + SB_FSBTODB);
        uint32_t devblk = shift < 17 ? f->fsize >> shift : 0;
        while (devblk > (uint32_t)FFS_SECTOR << f->devshift)
            f->devshift++;
        if (f->devshift)
            f->dirblk = 1024;
    }
    if (f->newfmt)
        f->maxsymlinklen = get32(sb + SB_MAXSYMLINKLEN);

    if (!power_of_2(*bsize) || *bsize < 4096 || *bsize > 65536 ||
        !power_of_2(f->fsize) || f->fsize < FFS_SECTOR || f->fsize > *bsize ||
        f->frag != *bsize / f->fsize || f->frag > 8) {
        *why = "bad block or fragment size";
        return -1;
    }
    if (!f->ncg || !f->ipg || !f->fpg || f->fpg % f->frag || f->inopb != *bsize / f->dinosize ||
        f->ipg % f->inopb || f->iblkno >= f->fpg ||
        f->ipg > *bsize * 8 ||         /* a group's inode map fits a block */
        (uint64_t)f->ncg * f->ipg > 0xffffffffu || !*size ||
        f->csaddr >= *size ||
        *size > (uint64_t)f->ncg * f->fpg ||
        *size <= (uint64_t)(f->ncg - 1) * f->fpg ||
        f->maxsymlinklen > (uint32_t)(FILSYS_NADDR * (u2 ? 8 : 4))) {
        *why = "cylinder group geometry does not add up";
        return -1;
    }
    return 0;
}

/* Where the superblock may be, in the order BSD looks: UFS2's usual place
 * first, then 4.2BSD's, then the one after a boot loader. */
static const uint32_t sb_places2[] = { 65536, 8192, 262144, 0 };
static const uint32_t sb_places1[] = { 8192, 0 };
static const uint32_t *sb_places(uint32_t magic) {
    return magic == FFS_UFS2_MAGIC ? sb_places2 : sb_places1;
}

/* Read `n` bytes (whole sectors) at filesystem byte `off`. */
static int ffs_bytes(filsys_edition_t *fs, void *buf, size_t n, uint64_t off) {
    return fs->io->read(fs, buf, n, (off_t)(fs->base + off)) ? -EIO : 0;
}

static int ffs_read_block(filsys_edition_t *fs, filsys_bno_t bno, uint8_t *buf) {
    if (bno >= fs->fsize)
        return -EIO;
    /* The last fragments of a volume may hold less than a whole block. */
    size_t n = fs->desc.bsize;
    uint64_t left = (fs->fsize - bno) * fs->ffs.fsize;
    if (n > left) {
        memset(buf + left, 0, n - (size_t)left);
        n = (size_t)left;
    }
    return ffs_bytes(fs, buf, n, bno * fs->ffs.fsize);
}

static int ffs_put(filsys_edition_t *fs, const void *buf, size_t n, uint64_t off) {
    return fs->io->write(fs, buf, n, (off_t)(fs->base + off)) ? -EIO : 0;
}

static int ffs_write_block(filsys_edition_t *fs, filsys_bno_t bno, const uint8_t *buf) {
    if (fs->readonly)
        return -EROFS;
    if (bno == 0 || bno >= fs->fsize)
        return -EIO;
    size_t n = fs->desc.bsize;
    uint64_t left = (fs->fsize - bno) * fs->ffs.fsize;
    if (n > left)
        n = (size_t)left;
    return ffs_put(fs, buf, n, bno * fs->ffs.fsize);
}

/* The byte offset of inode `ino`. */
static int ffs_iaddr(const filsys_edition_t *fs, uint32_t ino, uint64_t *off) {
    const ffs_state *f = &fs->ffs;
    if (ino == 0 || ino > fs->maxino)
        return -EINVAL;
    uint32_t cg = ino / f->ipg, in_cg = ino % f->ipg;
    filsys_bno_t frag = (filsys_bno_t)cg * f->fpg +
                        (filsys_bno_t)f->cgoffset * (cg & ~f->cgmask) +
                        f->iblkno + (in_cg / f->inopb) * f->frag;
    if (frag >= fs->fsize)
        return -EIO;
    *off = frag * f->fsize + (ino % f->inopb) * (uint64_t)f->dinosize;
    return 0;
}

/* The on-disk inode `ino` into di[FFS_DINODE]. */
static int ffs_dinode_with(filsys_edition_t *fs, uint32_t ino, uint8_t *di,
        uint8_t *sec) {
    uint64_t off;
    int rc = ffs_iaddr(fs, ino, &off);
    if (rc)
        return rc;
    if (ffs_bytes(fs, sec, FFS_SECTOR, off & ~(uint64_t)(FFS_SECTOR - 1)))
        return -EIO;
    memcpy(di, sec + (off & (FFS_SECTOR - 1)), fs->ffs.dinosize);
    return 0;
}

static int ffs_dinode(filsys_edition_t *fs, uint32_t ino, uint8_t *di) {
    struct {
        uint8_t sec[FFS_SECTOR];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = ffs_dinode_with(fs, ino, di, b->sec);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int ffs_dinode_put_with(filsys_edition_t *fs, uint32_t ino, const uint8_t *di,
        uint8_t *sec) {
    uint64_t off;
    int rc = ffs_iaddr(fs, ino, &off);
    if (rc)
        return rc;
    uint64_t at = off & ~(uint64_t)(FFS_SECTOR - 1);
    if (ffs_bytes(fs, sec, FFS_SECTOR, at))
        return -EIO;
    memcpy(sec + (off & (FFS_SECTOR - 1)), di, fs->ffs.dinosize);
    if ((ffs_ckkept(&fs->ffs, fs->desc.bo) & CK_INODE) && fs->desc.bo->get16(di)) {
        uint8_t *p = sec + (off & (FFS_SECTOR - 1));
        fs->desc.bo->put32(p + DI2_CKHASH, 0);
        fs->desc.bo->put32(p + DI2_CKHASH, ffs_crc32c(~(uint32_t)0, p, fs->ffs.dinosize));
    }
    return ffs_put(fs, sec, FFS_SECTOR, at);
}

static int ffs_dinode_put(filsys_edition_t *fs, uint32_t ino, const uint8_t *di) {
    struct {
        uint8_t sec[FFS_SECTOR];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = ffs_dinode_put_with(fs, ino, di, b->sec);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

int ffs_dinode_rehash(const filsys_edition_t *fs, uint8_t *di) {
    const byte_order_ops_t *bo = fs->desc.bo;
    if (!(ffs_ckkept(&fs->ffs, bo) & CK_INODE) || !bo->get16(di))
        return 0;
    uint32_t was = bo->get32(di + DI2_CKHASH);
    bo->put32(di + DI2_CKHASH, 0);
    uint32_t want = ffs_crc32c(~(uint32_t)0, di, fs->ffs.dinosize);
    bo->put32(di + DI2_CKHASH, want);
    return was != want;
}

int ffs_may_mend(const filsys_edition_t *fs, int mode, filsys_ask_t *ask,
                 const char *what, uint32_t n) {
    return !fs->readonly && (mode & (FILSYS_CK_YES | FILSYS_CK_PREEN | FILSYS_CK_ASK)) &&
           ask(mode, what, n);
}

/* FreeBSD's check hashes: the superblock's here, then the groups' and the
 * inodes'.  A wrong one counts as an error whether or not it is mended. */
void ffs_verify_hashes(filsys_edition_t *fs, filsys_check_t *rep, int mode,
                       filsys_ask_t *ask) {
    ffs_state *f = &fs->ffs;
    const byte_order_ops_t *bo = fs->desc.bo;
    uint32_t kept = ffs_ckkept(f, bo);
    if (!kept)
        return;
    if ((kept & CK_SUPERBLOCK) && !fs->desc.sbat) {
        uint32_t n = bo->get32(f->sb + SB_SBSIZE);
        uint8_t *all = n >= FFS_SBREAD && n <= FFS_SBMAX
                           ? filsys_alloc(FILSYS_AL_SCRATCH, n, 0) : NULL;
        if (!all || ffs_bytes(fs, all, n, f->sbloc)) {
            if (!fs->quiet) printf("superblock: check hash not verified: cannot read it\n");
            rep->errors++;
        } else {
            uint32_t was = bo->get32(all + SB_CKHASH);
            bo->put32(all + SB_CKHASH, 0);
            if (was != ffs_crc32c(~(uint32_t)0, all, n)) {
                if (!fs->quiet) printf("superblock: check hash wrong\n");
                rep->errors++;
                if (ffs_may_mend(fs, mode, ask, "rewrite superblock %u", 0))
                    f->dirty = 1;       /* written with its hash */
            }
        }
        if (all)
            filsys_free(FILSYS_AL_SCRATCH, all, n);
    }
    ffs_verify_cg_hashes(fs, rep, mode, ask);
}

/* A newly allocated inode: all zero but the next generation number. */
static int ffs_clear_inode_with(filsys_edition_t *fs, uint32_t ino,
        uint8_t *di) {
    int rc = ffs_dinode(fs, ino, di);
    if (rc)
        return rc;
    const struct diform *d = dif(fs);
    /* A generation number for the inode's next file.  The BSDs take one at
     * random for an inode that has none and count up from there; only FreeBSD
     * and OpenBSD use the top bit, so it is reached only where the volume can
     * be no one else's. */
    const uint32_t was = fs->desc.bo->get32(di + d->gen);
    uint32_t gen = was ? was + 1 : filsys_random() >> 1;
    const unsigned top = 1u << FILSYS_FLAVOR_FREEBSD | 1u << FILSYS_FLAVOR_OPENBSD;
    const int wide = fs->ffs.maybe && !(fs->ffs.maybe & ~top);
    if (!gen || (!wide && was < 0x80000000u && gen >= 0x80000000u))
        gen = 1;
    memset(di, 0, FFS_DINODE);
    fs->desc.bo->put32(di + d->gen, gen);
    return ffs_dinode_put(fs, ino, di);
}

int ffs_clear_inode(filsys_edition_t *fs, uint32_t ino) {
    struct {
        uint8_t di[FFS_DINODE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = ffs_clear_inode_with(fs, ino, b->di);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* NeXTSTEP keeps a short link in the inode of the old form too, and says so
 * with a flag (IC_FASTLINK; the bit is 4.4BSD's UF_NODUMP in the new form):
 * read from NeXTSTEP 3.3's CD, where 281 of 290 links are so.  It has no
 * blocks, so a link of the flag alone cannot be taken for one. */
enum { DI1_FLAGS = 100, NEXT_FASTLINK = 1, NEXT_LINKLEN = 60 };

/* Is this a symlink whose target is in the inode, where the addresses go? */
static int ffs_short_link(const filsys_edition_t *fs, const uint8_t *di) {
    const byte_order_ops_t *bo = fs->desc.bo;
    if ((bo->get16(di + DI_MODE) & fs->desc.ifmt) != fs->desc.iflnk)
        return 0;
    uint64_t size = get64(bo, di + dif(fs)->size);
    if (size < fs->ffs.maxsymlinklen)
        return 1;
    return !fs->ffs.newfmt && !fs->ffs.ufs2 && size && size <= NEXT_LINKLEN &&
           (bo->get32(di + DI1_FLAGS) & NEXT_FASTLINK) && !bo->get32(di + di1.blocks);
}

static uint64_t ffs_max_file(const filsys_desc_t *d) {
    uint64_t n = d->nindir;
    return (d->ndaddr + n + n * n + n * n * n) * (uint64_t)d->bsize;
}

static int ffs_read_inode_with(filsys_edition_t *fs, uint32_t ino, filsys_inode_t *ip,
        uint8_t *di) {
    int rc = ffs_dinode(fs, ino, di);
    if (rc)
        return rc;
    const struct diform *d = dif(fs);
    uint16_t (*get16)(const uint8_t *) = fs->desc.bo->get16;
    uint32_t (*get32)(const uint8_t *) = fs->desc.bo->get32;
    memset(ip, 0, sizeof *ip);
    ip->ino = ino;
    ip->mode = get16(di + DI_MODE);
    ip->nlink = (int16_t)get16(di + DI_NLINK);
    ip->uid = fs->ffs.newfmt ? get32(di + d->uid) : get16(di + DI_UID16);
    ip->gid = fs->ffs.newfmt ? get32(di + d->gid) : get16(di + DI_GID16);
    ip->size = get64(fs->desc.bo, di + d->size);
    if (ip->size > ffs_max_file(&fs->desc))
        return -EIO;   /* no block map reaches that far: damage */
    ip->atime = get_time(fs, di, d->atime);
    ip->mtime = get_time(fs, di, d->mtime);
    ip->ctime = get_time(fs, di, d->ctime);
    ip->atime_nsec = get_nsec(fs, di, d->atimens);
    ip->mtime_nsec = get_nsec(fs, di, d->mtimens);
    ip->ctime_nsec = get_nsec(fs, di, d->ctimens);
    if (fs->ffs.ufs2) {
        ip->birthtime = (int64_t)get64(fs->desc.bo, di + DI2_BTIME);
        ip->birthtime_nsec = get_nsec(fs, di, DI2_BIRTHNS);
    }
    /* 4.2BSD has nothing there, and Solaris something else */
    if (!fs->ffs.oldcg && !fs->ffs.solaris)
        ip->flags = get32(di + d->flags);
    uint32_t t = ip->mode & fs->desc.ifmt;
    int w = fs->ffs.ufs2 ? 8 : 4;
    if (t == fs->desc.ifchr || t == fs->desc.ifblk)
        /* Solaris on a little-endian machine keeps the word in di_db[1]
         * (illumos ufs_inode.h, i_ordev); it is never written back. */
        ip->addr[0] = fs->ffs.ufs2 ? get64(fs->desc.bo, di + d->db)
                      : get32(di + d->db + (fs->ffs.solaris && fs->desc.bo == &bo_le ? 4 : 0));
    else if (!ffs_short_link(fs, di))
        for (int i = 0; i < fs->desc.niaddr; i++)
            ip->addr[i] = fs->ffs.ufs2 ? get64(fs->desc.bo, di + d->db + w * i)
                                       : get32(di + d->db + w * i);
    return 0;
}

static int ffs_read_inode(filsys_edition_t *fs, uint32_t ino, filsys_inode_t *ip) {
    struct {
        uint8_t di[FFS_DINODE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = ffs_read_inode_with(fs, ino, ip, b->di);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* The runs of fragments that hold a UFS2 inode's extended attributes: up to
 * NXADDR, each of a block, the last as long as the attributes need.  Returns
 * how many, and sets bno[] and n[]. */
static int ffs_ext_runs_with(filsys_edition_t *fs, uint32_t ino, filsys_bno_t *bno,
                        uint32_t *n,
        uint8_t *di) {
    if (!fs->ffs.ufs2)
        return 0;
    if (ffs_dinode(fs, ino, di))
        return 0;
    const byte_order_ops_t *bo = fs->desc.bo;
    uint64_t left = bo->get32(di + DI2_EXTSIZE);
    int k = 0;
    for (int i = 0; i < NXADDR && left; i++) {
        uint64_t take = left > fs->desc.bsize ? fs->desc.bsize : left;
        filsys_bno_t a = get64(bo, di + DI2_EXTB + 8 * i);
        left -= take;
        if (!a)
            continue;
        bno[k] = a;
        n[k++] = (uint32_t)((take + fs->ffs.fsize - 1) / fs->ffs.fsize);
    }
    return k;
}

static int ffs_ext_runs(filsys_edition_t *fs, uint32_t ino, filsys_bno_t *bno,
                        uint32_t *n) {
    struct {
        uint8_t di[FFS_DINODE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = ffs_ext_runs_with(fs, ino, bno, n, b->di);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

int ffs_mark_extra(filsys_edition_t *fs, const filsys_inode_t *ip, filsys_chkctx_t *cx) {
    filsys_bno_t bno[NXADDR];
    uint32_t n[NXADDR];
    int k = ffs_ext_runs(fs, ip->ino, bno, n);
    if (k < 0)
        return k;
    for (int i = 0; i < k; i++)
        filsys_mark_run(fs, cx, bno[i], n[i]);
    return 0;
}

/* di_blocks: the sectors the inode's blocks take, the tail being only as long
 * as the size needs. */
int ffs_sectors(filsys_edition_t *fs, const filsys_inode_t *ip, uint64_t *out) {
    uint64_t blocks;
    int rc = filsys_allocated_blocks(fs, ip, &blocks);
    if (rc)
        return rc;
    uint64_t frags = blocks * fs->ffs.frag;
    uint32_t t = ip->mode & fs->desc.ifmt;
    if (ip->size && t != fs->desc.ifchr && t != fs->desc.ifblk) {
        filsys_bno_t lbn = filsys_div(ip->size - 1, fs->desc.bsize);
        if (lbn < (filsys_bno_t)fs->desc.ndaddr && ip->addr[lbn])
            frags -= fs->ffs.frag - ffs_nfrags(fs, lbn, ip->size);
    }
    filsys_bno_t xb[NXADDR];
    uint32_t xn[NXADDR];
    int k = ffs_ext_runs(fs, ip->ino, xb, xn);
    if (k < 0)
        return k;
    for (int i = 0; i < k; i++)
        frags += xn[i];
    *out = frags * (fs->ffs.fsize / FFS_SECTOR);   /* in 512-byte sectors */
    return 0;
}

static int ffs_write_inode_with(filsys_edition_t *fs, uint32_t ino, const filsys_inode_t *ip,
        uint8_t *di) {
    if (fs->readonly)
        return -EROFS;
    const byte_order_ops_t *bo = fs->desc.bo;
    if (!fs->ffs.newfmt && (ip->uid > 0xffff || ip->gid > 0xffff))
        return -EINVAL;
    int rc = ffs_dinode(fs, ino, di);
    if (rc)
        return rc;
    const struct diform *d = dif(fs);
    int u2 = fs->ffs.ufs2, w = u2 ? 8 : 4;
    int fast = ffs_short_link(fs, di);   /* before the fields change */
    int wasdir = (bo->get16(di + DI_MODE) & fs->desc.ifmt) == fs->desc.ifdir;
    int isdir = (ip->mode & fs->desc.ifmt) == fs->desc.ifdir;
    filsys_bno_t xb[NXADDR];
    uint32_t xn[NXADDR];
    int nx = 0;

    if (ip->mode == 0) {   /* freed: nothing left but the generation */
        nx = ffs_ext_runs(fs, ino, xb, xn);   /* its attributes go with it */
        if (nx < 0)
            return nx;
        uint32_t gen = bo->get32(di + d->gen);
        memset(di, 0, FFS_DINODE);
        bo->put32(di + d->gen, gen);
    } else {
        uint64_t sectors = 0;
        rc = ffs_sectors(fs, ip, &sectors);
        if (rc)
            return rc;
        if (!u2 && sectors > UINT32_MAX)
            return -EFBIG;   /* UFS1 counts a file's sectors in 32 bits */
        bo->put16(di + DI_MODE, (uint16_t)ip->mode);
        bo->put16(di + DI_NLINK, (uint16_t)ip->nlink);
        if (fs->ffs.newfmt) {
            bo->put32(di + d->uid, ip->uid);
            bo->put32(di + d->gid, ip->gid);
        } else {
            bo->put16(di + DI_UID16, (uint16_t)ip->uid);
            bo->put16(di + DI_GID16, (uint16_t)ip->gid);
        }
        put64(bo, di + d->size, ip->size);
        put_time(fs, di, d->atime, d->atimens, ip->atime, ip->atime_nsec);
        put_time(fs, di, d->mtime, d->mtimens, ip->mtime, ip->mtime_nsec);
        put_time(fs, di, d->ctime, d->ctimens, ip->ctime, ip->ctime_nsec);
        if (u2) {
            put64(bo, di + d->blocks, sectors >> fs->ffs.devshift);
            if (!bo->get32(di + DI2_BLKSIZE))
                bo->put32(di + DI2_BLKSIZE, fs->desc.bsize);
            if (ip->birthtime || ip->birthtime_nsec)
                put_time(fs, di, DI2_BTIME, DI2_BIRTHNS, ip->birthtime,
                         ip->birthtime_nsec);
            else if (!get64(bo, di + DI2_BTIME))   /* created now */
                put_time(fs, di, DI2_BTIME, DI2_BIRTHNS, ip->ctime,
                         ip->ctime_nsec);
        } else {
            bo->put32(di + d->blocks, (uint32_t)(sectors >> fs->ffs.devshift));
        }
        uint32_t t = ip->mode & fs->desc.ifmt;
        if (t == fs->desc.ifchr || t == fs->desc.ifblk) {
            if (u2)
                put64(bo, di + d->db, ip->addr[0]);
            else
                bo->put32(di + d->db, (uint32_t)ip->addr[0]);
        } else {
            /* a short symlink has no addresses: its bytes stay where they are */
            int inl = t == fs->desc.iflnk && !sectors &&
                      (fast || ip->size < fs->ffs.maxsymlinklen);
            if (!inl)
                for (int i = 0; i < fs->desc.niaddr; i++) {
                    if (u2)
                        put64(bo, di + d->db + w * i, ip->addr[i]);
                    else
                        bo->put32(di + d->db + w * i, (uint32_t)ip->addr[i]);
                }
        }
    }
    rc = ffs_dinode_put(fs, ino, di);
    for (int i = 0; !rc && i < nx; i++)
        rc = ffs_free_run(fs, xb[i], xn[i]);   /* after the inode no longer names them */
    if (!rc && wasdir != isdir)
        rc = ffs_count_dir(fs, ino, isdir ? 1 : -1);
    return rc;
}

static int ffs_write_inode(filsys_edition_t *fs, uint32_t ino, const filsys_inode_t *ip) {
    struct {
        uint8_t di[FFS_DINODE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = ffs_write_inode_with(fs, ino, ip, b->di);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int ffs_inline_write_with(filsys_edition_t *fs, filsys_inode_t *ip,
                            const char *target, size_t len, int *done,
        uint8_t *di) {
    /* A NeXT volume (the old form, 1024-byte directory chunks) keeps every
     * short link in the inode: NetBSD and Darwin take one there by its length
     * alone, NeXTSTEP by its flag. */
    int next = !fs->ffs.newfmt && !fs->ffs.ufs2 && fs->ffs.dirblk == 1024 &&
               len < NEXT_LINKLEN;
    if (len >= fs->ffs.maxsymlinklen && !next)
        return 0;
    int rc = ffs_dinode(fs, ip->ino, di);
    if (!rc) {
        memset(di + dif(fs)->db, 0, FILSYS_NADDR * (fs->ffs.ufs2 ? 8 : 4));
        memcpy(di + dif(fs)->db, target, len);
        if (next) {   /* the size too, so the store below knows the link */
            put64(fs->desc.bo, di + dif(fs)->size, len);
            fs->desc.bo->put32(di + DI1_FLAGS,
                               fs->desc.bo->get32(di + DI1_FLAGS) | NEXT_FASTLINK);
        }
        rc = ffs_dinode_put(fs, ip->ino, di);
    }
    if (!rc) {
        ip->size = len;
        rc = ffs_write_inode(fs, ip->ino, ip);
    }
    *done = rc;
    return 1;
}

static int ffs_inline_write(filsys_edition_t *fs, filsys_inode_t *ip,
                            const char *target, size_t len, int *done) {
    struct {
        uint8_t di[FFS_DINODE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        {
        *done = -ENOMEM;
        return 1;
    }
    int rc = ffs_inline_write_with(fs, ip, target, len, done, b->di);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int ffs_inline_read_with(filsys_edition_t *fs, const filsys_inode_t *ip,
                           uint8_t *buf, size_t size, off_t off, ssize_t *done,
        uint8_t *di) {
    if ((ip->mode & fs->desc.ifmt) != fs->desc.iflnk)
        return 0;
    int rc = ffs_dinode(fs, ip->ino, di);
    if (!rc && !ffs_short_link(fs, di))
        return 0;
    if (rc) {
        *done = rc;
    } else if (off < 0) {
        *done = -EINVAL;
    } else if ((uint64_t)off >= ip->size) {
        *done = 0;
    } else {
        size_t n = (size_t)(ip->size - (uint64_t)off);
        if (n > size)
            n = size;
        memcpy(buf, di + dif(fs)->db + off, n);
        *done = (ssize_t)n;
    }
    return 1;
}

static int ffs_inline_read(filsys_edition_t *fs, const filsys_inode_t *ip,
                           uint8_t *buf, size_t size, off_t off, ssize_t *done) {
    struct {
        uint8_t di[FFS_DINODE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        {
        *done = -ENOMEM;
        return 1;
    }
    int rc = ffs_inline_read_with(fs, ip, buf, size, off, done, b->di);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static uint8_t ffs_inode_state(filsys_edition_t *fs, uint32_t ino, uint32_t mode) {
    (void)ino;
    if (mode == 0)
        return FILSYS_IN_UNALLOC;
    uint32_t t = mode & fs->desc.ifmt;
    if (t == fs->desc.ifdir) return FILSYS_IN_IDIR;
    if (t == fs->desc.ifchr) return FILSYS_IN_ICHR;
    if (t == fs->desc.ifblk) return FILSYS_IN_IBLK;
    if (t == fs->desc.ififo) return FILSYS_IN_IPIPE;
    if (t == fs->desc.ifsock) return FILSYS_IN_ICHR;   /* no blocks, as 2.11 */
    return t == fs->desc.ifreg || t == fs->desc.iflnk ? FILSYS_IN_IREG
                                                     : FILSYS_IN_UNKNOWN;
}

/* What di_blocks says, in 512-byte sectors (the descriptor's stat_unit). */
static int ffs_allocated_with(filsys_edition_t *fs, const filsys_inode_t *ip, uint64_t *out,
        uint8_t *di) {
    int rc = ffs_dinode(fs, ip->ino, di);
    if (rc)
        return rc;
    *out = fs->ffs.ufs2 ? get64(fs->desc.bo, di + di2.blocks)
                        : fs->desc.bo->get32(di + di1.blocks);
    *out <<= fs->ffs.devshift;
    return 0;
}

static int ffs_allocated(filsys_edition_t *fs, const filsys_inode_t *ip, uint64_t *out) {
    struct {
        uint8_t di[FFS_DINODE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = ffs_allocated_with(fs, ip, out, b->di);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* The totals into the superblock, in the old fields and, where they are kept,
 * the later ones. */
/* Does the superblock keep the fields that came after 4.4BSD's? */
static int sb_has_new(const ffs_state *f, const uint8_t *sb) {
    return f->ufs2 || (!f->oldcg && (sb[SB_OLDFLAGS] & OLDFLAGS_UPDATED));
}

static void ffs_sb_totals(filsys_edition_t *fs) {
    const byte_order_ops_t *bo = fs->desc.bo;
    const ffs_state *f = &fs->ffs;
    const uint64_t v[4] = { f->ndir, f->nbfree, f->nifree, f->nffree };
    uint32_t now = (uint32_t)filsys_now();
    /* the old fields: UFS1's own, and a UFS2 volume's copy where it keeps one */
    int old = !f->ufs2;
    for (int i = 0; i < 4 && !old; i++)
        old = bo->get32(f->sb + SB_NDIR + 4 * i) != 0;
    for (int i = 0; i < 4 && old; i++)
        bo->put32(f->sb + SB_NDIR + 4 * i,   /* UFS2's copy stops at its limit */
                  v[i] > UINT32_MAX ? UINT32_MAX : (uint32_t)v[i]);
    if (!f->ufs2)
        bo->put32(f->sb + SB_TIME, now);
    /* FreeBSD, once it has had a UFS1 volume mounted, reads these even where
     * the flag is clear */
    if (sb_has_new(f, f->sb) ||
        (!f->oldcg && bo->get32(f->sb + SB_MAXBSIZE) == fs->desc.bsize)) {
        for (int i = 0; i < 4; i++)
            put64(bo, f->sb + SB_CSTOTAL64 + 8 * i, v[i]);
        put64(bo, f->sb + SB_TIME64, now);
    }
}

/* Write the summary area and the superblock. */
int ffs_flush(filsys_edition_t *fs) {
    ffs_state *f = &fs->ffs;
    if (fs->readonly || !f->sb || !f->dirty)
        return 0;
    if (ffs_put(fs, f->cs, f->cssize, (uint64_t)f->csaddr * f->fsize))
        return -EIO;
    ffs_sb_totals(fs);
    if (ffs_ckkept(f, fs->desc.bo) & CK_SUPERBLOCK) {
        /* the hash covers fs_sbsize bytes, of which the engine keeps the first
         * FFS_SBREAD: take the rest as it is on the volume */
        uint32_t n = fs->desc.bo->get32(f->sb + SB_SBSIZE);
        if (n < FFS_SBREAD || n > FFS_SBMAX)
            return -EIO;
        uint8_t *all = filsys_alloc(FILSYS_AL_SCRATCH, n, 0);
        if (!all)
            return -ENOMEM;
        int rc = ffs_bytes(fs, all, n, f->sbloc);
        if (!rc) {
            memcpy(all, f->sb, FFS_SBREAD);
            fs->desc.bo->put32(all + SB_CKHASH, 0);
            fs->desc.bo->put32(f->sb + SB_CKHASH, ffs_crc32c(~(uint32_t)0, all, n));
        }
        filsys_free(FILSYS_AL_SCRATCH, all, n);
        if (rc)
            return -EIO;
    }
    if (ffs_put(fs, f->sb, FFS_SBREAD, f->sbloc))
        return -EIO;
    f->dirty = 0;
    return 0;
}

static int ffs_flags_at(int flavor);

static int ffs_set_clean(filsys_edition_t *fs, int clean) {
    if (fs->readonly || !fs->ffs.sb)
        return 0;
    uint8_t *sb = fs->ffs.sb;
    const byte_order_ops_t *bo = fs->desc.bo;
    sb[SB_CLEAN] = (uint8_t)clean;
    sb[SB_FMOD] = 0;
    /* FS_UNCLEAN says the volume was not clean when mounted, which none
     * written here was: the systems' mounts and fsck clear it too.  The
     * "needs fsck" flag goes when the volume is clean.  Both where the
     * format's systems keep flags; the newer place only where the updated bit
     * says they are there (1308 is otherwise a count) */
    sb[SB_OLDFLAGS] &= (uint8_t)~FLAGS_UNCLEAN;
    const uint32_t drop = FLAGS_UNCLEAN | (clean ? (uint32_t)FLAGS_NEEDSFSCK : 0);
    if (sb_has_new(&fs->ffs, sb) && (sb[SB_OLDFLAGS] & OLDFLAGS_UPDATED))
        for (int fl = FILSYS_FLAVOR_OPENBSD; fl <= FILSYS_FLAVOR_FREEBSD; fl++) {
            int at = ffs_flags_at(fl);
            /* where FreeBSD says it keeps check hashes, 1308 says which */
            if (at == SB_FLAGS_OBSD &&
                (bo->get32(sb + SB_FLAGS_BSD) & FLAGS_METACKHASH))
                continue;
            if (at && (fs->ffs.format & (1u << fl)))
                bo->put32(sb + at, bo->get32(sb + at) & ~drop);
        }
    /* FreeBSD's time of the last read-write mount; on a volume that may be
     * another's it would pass for FreeBSD's mark */
    if (!clean && fs->ffs.maybe == 1u << FILSYS_FLAVOR_FREEBSD &&
        sb_has_new(&fs->ffs, sb))
        put64(bo, sb + SB_FBSD_MTIME, (uint64_t)filsys_now());
    fs->fmod = !clean;
    fs->ffs.dirty = 1;
    return ffs_flush(fs);
}

/* Marking it in use, which a mount does once it holds the lock: here an
 * unclean volume is refused, so that a second writer of one already mounted
 * hears of the lock instead. */
static int ffs_mark_dirty(filsys_edition_t *fs) {
    if (fs->fmod && !fs->desc.repair) {
        if (!fs->quiet) printf("ufs: not writable: it was not unmounted cleanly: check it with "
               "fsck first\n");
        return -EROFS;
    }
    return ffs_set_clean(fs, 0);
}

static int ffs_mark_clean(filsys_edition_t *fs) {
    return ffs_set_clean(fs, 1);
}

/* Why this volume's groups cannot be read for writing or checking, or NULL. */
static const char *ffs_no_maps(const filsys_edition_t *fs, const uint8_t *sb) {
    const ffs_state *f = &fs->ffs;
    if (!f->ufs2 && !f->oldcg && fs->desc.bo->get32(sb + SB_POSTBLFORMAT) != 1)
        return "its form of cylinder group is not known";
    if (f->oldcg &&
        (!f->cpg || f->cpg > OCG_MAXCPG || f->ipg > OCG_MAXIPG || !f->nspf ||
         f->nspf > 128 || !f->spc || !f->nsect ||
         (uint64_t)(f->fpg - 1) * f->nspf / f->spc >= f->cpg ||
         OCG_FREE + ((uint64_t)f->fpg + 7) / 8 > f->cgsize))
        return "its 4.2BSD cylinder groups do not add up";
    if (f->ncg > FFS_MAXCG)
        return "it has more cylinder groups than are supported";
    if (!f->cgsize || f->cgsize > fs->desc.bsize || f->cgsize % f->fsize ||
        f->cssize % f->fsize || f->cssize < (uint64_t)f->ncg * 16 ||
        f->cssize > (uint64_t)f->ncg * 16 + 65536 ||
        (uint64_t)f->csaddr + f->cssize / f->fsize > fs->fsize ||
        f->dblkno < f->iblkno || f->dblkno >= f->fpg)
        return "its cylinder group sizes do not add up";
    return NULL;
}

/* Where a system keeps its fs_flags: 0 if it has none. */
static int ffs_flags_at(int flavor) {
    switch (flavor) {
    case FILSYS_FLAVOR_OPENBSD:
        return SB_FLAGS_OBSD;
    case FILSYS_FLAVOR_NETBSD:
    case FILSYS_FLAVOR_FREEBSD:
        return SB_FLAGS_BSD;
    default:
        return 0;
    }
}

/* Why the volume's own system's features forbid writing it, or NULL: each
 * system's flags, and what its journals and check hashes would make of
 * writing that does not keep them. */
static const char *ffs_flags_refuse(int flavor, unsigned format,
                                    const byte_order_ops_t *bo,
                                    const uint8_t *sb, int repair) {
    int at = ffs_flags_at(flavor);
    uint32_t fl = at ? bo->get32(sb + at) : 0;
    if (flavor == FILSYS_FLAVOR_NETBSD || flavor == FILSYS_FLAVOR_FREEBSD) {
        /* they read the old byte until the volume says the flags have moved */
        if (!(sb[SB_OLDFLAGS] & OLDFLAGS_UPDATED))
            fl = sb[SB_OLDFLAGS];
        /* where it may be OpenBSD's, a number that large is its fsck's time */
        else if ((format & (1u << FILSYS_FLAVOR_OPENBSD)) && fl >= 0x10000000u)
            fl = 0;
    }
    uint32_t harmless = FLAGS_COMMON;
    if (repair)
        harmless |= FLAGS_NEEDSFSCK;
    switch (flavor) {
    case FILSYS_FLAVOR_FREEBSD:
        harmless |= FLAGS_FBSD_MORE;
        if (bo->get32(sb + SB_METACKHASH) & CK_OTHERS)
            return "it keeps check hashes of indirect blocks or directories "
                   "(fs_metackhash), which writing would break";
        if (fl & (FLAGS_SUJ | FLAGS_GJOURNAL))
            return "it has a journal, which writing would break";
        harmless |= FLAGS_METACKHASH;   /* kept up here */
        break;
    case FILSYS_FLAVOR_NETBSD:
        harmless |= FLAGS_NBSD_MORE;
        if (fl & FLAGS_WAPBL)
            return "it has a write-ahead log, which writing would break";
        if (fl & (FLAGS_QUOTA2 | FLAGS_SUJ | FLAGS_GJOURNAL))
            return "it has quotas or a journal, which writing would break";
        break;
    case FILSYS_FLAVOR_FREEBSD22:
    case FILSYS_FLAVOR_FREEBSD45:
        /* one byte at 211; 1308 and 1312 are counts from 4.5 on */
        fl = sb[SB_OLDFLAGS];
        harmless = FLAGS_UNCLEAN | FLAGS_SOFTDEP_OLD;
        break;
    case FILSYS_FLAVOR_OPENBSD:
        /* of a UFS1 volume it takes the flags from the old byte at every
         * mount, whatever the newer word says */
        if (bo->get32(sb + SB_MAGIC) == FFS_UFS1_MAGIC &&
            (sb[SB_OLDFLAGS] & ~(FLAGS_UNCLEAN | FLAGS_SOFTDEP_OLD | OLDFLAGS_UPDATED |
                                 (repair ? FLAGS_NEEDSFSCK : 0))))
            return "its system's flags name a feature that writing would break";
        harmless = 0x01 | 0x80 | (repair ? FLAGS_NEEDSFSCK : 0);
        break;
    default:    /* 4.4BSD has no flags in either place: another system's */
        fl = bo->get32(sb + SB_FLAGS_OBSD) | bo->get32(sb + SB_FLAGS_BSD);
        harmless = FLAGS_UNCLEAN;
        break;
    }
    if (fl & ~harmless)
        return "its system's flags name a feature that writing would break";
    return NULL;
}

/* A Solaris volume with a log whose changes are not all in place (illumos
 * fs_rolled): copied while mounted, or not unmounted.  The log is not read, so
 * what was last written may not be seen. */
static int ffs_unrolled(const uint8_t *sb, const byte_order_ops_t *bo) {
    return bo->get32(sb + SB_SUNLOGBNO) && bo->get32(sb + SB_SUNROLLED) == FFS_NEED_ROLL;
}

/* Why this volume may not be written, or NULL. */
static const char *ffs_unwritable(const filsys_edition_t *fs, const uint8_t *sb) {
    uint32_t (*get32)(const uint8_t *) = fs->desc.bo->get32;
    const char *why = ffs_no_maps(fs, sb);
    if (why)
        return why;
    if (ffs_solaris(sb, fs->desc.bo, fs->ffs.ufs2))
        return "it is a Solaris file system, whose fs_state writing here "
               "would leave wrong";
    /* a plain 4.4BSD volume has both places spare, later fields or not;
     * 4.2BSD's has its rotational tables there */
    /* whoever made it, keep the rules of every system whose format it can be */
    if (sb_has_new(&fs->ffs, sb) || !fs->ffs.oldcg)
        for (int fl = FILSYS_FLAVOR_44BSD; fl <= FILSYS_FLAVOR_FREEBSD45; fl++) {
            if (!(fs->ffs.format & (1u << fl)))
                continue;
            /* 4.4BSD has no flags: its rule, that any there are another's, is
             * for a volume no system with flags can have */
            if (fl == FILSYS_FLAVOR_44BSD && (fs->ffs.format & ~FLM_44))
                continue;
            const char *flag = ffs_flags_refuse(fl, fs->ffs.format, fs->desc.bo, sb,
                                                fs->desc.repair);
            if (flag)
                return flag;
        }
    if (sb_has_new(&fs->ffs, sb))
        for (int i = 0; i < SB_NSNAP; i++)
            if (get32(sb + SB_SNAPINUM + 4 * i))
                return "it has snapshots, which writing would break";
    return NULL;
}

/* Follow the whole tree from the root for what the systems leave in the
 * inodes.  Done only where the superblock leaves more than one system, or
 * size of directory block, possible. */
typedef int (*ffs_reader)(void *ctx, uint8_t *buf, size_t n, uint64_t off);

enum { WALK_BLOCK = 4096 };     /* bytes read at once */

typedef struct {
    uint8_t  dir[FFS_DINODE], child[FFS_DINODE], block[WALK_BLOCK], ind[WALK_BLOCK];
} ffs_walkbuf;

/* The directories still to be read, as (inode, depth), grown as found. */
typedef struct {
    uint32_t *v;
    size_t n, cap;
} ffs_queue;

static int ffs_queue_push(ffs_queue *q, uint32_t ino, uint32_t depth) {
    if (q->n == q->cap) {
        size_t cap = q->cap ? q->cap * 2 : 64;
        uint32_t *v = filsys_alloc(FILSYS_AL_SCRATCH, cap * 2 * sizeof *v, 0);
        if (!v)
            return -ENOMEM;
        if (q->v) {
            memcpy(v, q->v, q->n * 2 * sizeof *v);
            filsys_free(FILSYS_AL_SCRATCH, q->v, q->cap * 2 * sizeof *v);
        }
        q->v = v;
        q->cap = cap;
    }
    q->v[2 * q->n] = ino;
    q->v[2 * q->n + 1] = depth;
    q->n++;
    return 0;
}

/* Where group `cg` starts, in fragments: its metadata may be staggered. */
static uint64_t ffs_group_at(const ffs_state *f, uint32_t cg) {
    return (uint64_t)cg * f->fpg + (uint64_t)f->cgoffset * (cg & ~f->cgmask);
}

static int walk_inode(const ffs_state *f, uint32_t ino, uint8_t *di,
                      ffs_reader rd, void *ctx) {
    uint64_t at = (ffs_group_at(f, ino / f->ipg) + f->iblkno) * f->fsize +
                  (uint64_t)(ino % f->ipg) * f->dinosize;
    return rd(ctx, di, f->dinosize, at);
}

static void walk_marks(const ffs_state *f, const byte_order_ops_t *bo, uint8_t *di,
                       uint32_t depth, ffs_cgmarks *m) {
    if ((bo->get16(di + DI_MODE) & 0170000) == 0040000) {
        uint32_t kept = bo->get32(di + (f->ufs2 ? DI2_DIRDEPTH : DI1_DIRDEPTH));
        if (kept) {
            m->depth_ok += kept == depth;
            m->depth_bad += kept != depth;
        }
    }
    if (!f->ufs2)
        return;
    m->born += get64(bo, di + DI2_BTIME) != 0 && bo->get32(di + DI2_BIRTHNS) != 0;
    uint32_t was = bo->get32(di + DI2_CKHASH);
    if (was) {      /* the last thing looked at: the field is cleared to sum */
        bo->put32(di + DI2_CKHASH, 0);
        m->hash_ok += ffs_crc32c(~(uint32_t)0, di, f->dinosize) == was;
    }
}

/* The address of block `lbn` of the directory inode `di`, 0 if it has none.
 * `ib` holds WALK_BLOCK bytes. */
static uint64_t walk_bmap(const ffs_state *f, const byte_order_ops_t *bo,
                          const uint8_t *di, uint64_t lbn, uint64_t size,
                          ffs_reader rd, void *ctx, uint8_t *ib) {
    uint32_t width = f->ufs2 ? 8 : 4;
    uint32_t nindir = f->frag * f->fsize / width;
    int level = -1;
    uint64_t span = 1;
    if (lbn >= 12) {
        lbn -= 12;
        for (level = 0, span = nindir; level < 3 && lbn >= span; level++) {
            lbn -= span;
            span *= nindir;
        }
        if (level == 3)
            return 0;
    }
    uint64_t slot = level < 0 ? lbn : 12 + (uint64_t)level;
    uint64_t at = f->ufs2 ? get64(bo, di + di2.db + 8 * slot)
                          : bo->get32(di + di1.db + 4 * slot);
    for (; level >= 0; level--) {
        span = filsys_div(span, nindir);
        uint64_t i = filsys_div(lbn, (uint32_t)span) * width;   /* span < 2^32 here */
        lbn = filsys_mod(lbn, (uint32_t)span);
        if (!at || at >= size ||
            rd(ctx, ib, WALK_BLOCK, at * f->fsize + i / WALK_BLOCK * WALK_BLOCK))
            return 0;
        at = f->ufs2 ? get64(bo, ib + i % WALK_BLOCK) : bo->get32(ib + i % WALK_BLOCK);
    }
    return at;
}

/* NeXT's DIRBLKSIZ is 1024, the other 4.2BSD volumes' 512, and the superblock
 * does not say which: a directory does, an entry of whose 1024 bytes runs
 * over byte 512, the entries then ending on byte 1024 exactly. */
static int ffs_next_dirs(const byte_order_ops_t *bo, const uint8_t *dir) {
    uint32_t at = 0, over = 0;
    while (at < 1024) {
        uint32_t len = bo->get16(dir + at + 4);
        if (len < 8 || len % 4 || at + len > 1024)
            return 0;
        over |= at < 512 && at + len > 512;
        at += len;
    }
    return over;
}

/* Visit the entries of the `len` bytes of directory at w->block. */
static int walk_entries(const ffs_state *f, const byte_order_ops_t *bo, uint32_t len,
                        uint32_t depth, uint64_t total, ffs_reader rd, void *ctx,
                        ffs_walkbuf *w, uint8_t *seen, ffs_queue *q, ffs_cgmarks *m) {
    for (uint32_t p = 0; p + 8 <= len; ) {
        const uint8_t *e = w->block + p;
        uint32_t ino = bo->get32(e), rl = bo->get16(e + 4);
        if (rl < 8 || rl > len - p)
            break;
        p += rl;
        if (ino <= FFS_ROOTINO || ino >= total ||
            (seen[ino >> 3] & (1u << (ino & 7))))
            continue;
        if (rl >= 10 && e[8] == '.' && (!e[9] || (e[9] == '.' && rl >= 11 && !e[10])))
            continue;
        seen[ino >> 3] |= (uint8_t)(1u << (ino & 7));
        if (walk_inode(f, ino, w->child, rd, ctx))
            continue;
        int dir = (bo->get16(w->child + DI_MODE) & 0170000) == 0040000;
        if (f->newfmt)      /* the old inodes keep other things where these are */
            walk_marks(f, bo, w->child, depth + 1, m);
        if (dir && ffs_queue_push(q, ino, depth + 1))
            return -ENOMEM;
    }
    return 0;
}

/* Every directory, and every inode a name leads to.  *dirblk becomes 1024 if
 * an old volume's directories show NeXT's.  0 or -ENOMEM, the marks of the
 * walk then dropped: part of a tree shows nothing. */
static int ffs_walk(const ffs_state *f, const byte_order_ops_t *bo, uint64_t size,
                    ffs_reader rd, void *ctx, ffs_cgmarks *m, uint16_t *dirblk) {
    if (!f->ipg || !f->ncg || f->dinosize > FFS_DINODE)
        return 0;
    uint64_t total = (uint64_t)f->ncg * f->ipg;
    uint32_t fblock = f->frag * f->fsize;
    if (total > UINT32_MAX || !fblock)
        return 0;
    size_t seensize = (size_t)(total / 8 + 1);
    ffs_walkbuf *w = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *w, 0);
    uint8_t *seen = w ? filsys_alloc(FILSYS_AL_SCRATCH, seensize, 1) : NULL;
    ffs_queue q = { NULL, 0, 0 };
    int rc = seen ? ffs_queue_push(&q, FFS_ROOTINO, 0) : -ENOMEM;
    int next = !f->newfmt && !f->ufs2 && f->fsize >= 1024;
    for (size_t k = 0; !rc && k < q.n; k++) {
        if (walk_inode(f, q.v[2 * k], w->dir, rd, ctx) ||
            (bo->get16(w->dir + DI_MODE) & 0170000) != 0040000)
            continue;
        uint64_t left = get64(bo, w->dir + (f->ufs2 ? di2.size : di1.size));
        for (uint64_t lbn = 0; !rc && left; lbn++) {
            uint64_t at = walk_bmap(f, bo, w->dir, lbn, size, rd, ctx, w->ind);
            uint32_t inblock = left < fblock ? (uint32_t)left : fblock;
            left -= inblock;
            if (!at || at >= size)      /* a directory has no holes */
                break;
            for (uint32_t off = 0; !rc && off < inblock; off += WALK_BLOCK) {
                uint32_t len = inblock - off < WALK_BLOCK ? inblock - off : WALK_BLOCK;
                if (rd(ctx, w->block, len, at * f->fsize + off))
                    break;
                for (uint32_t d = 0; next && d + 1024 <= len; d += 1024)
                    if (ffs_next_dirs(bo, w->block + d))
                        *dirblk = 1024;
                rc = walk_entries(f, bo, len, q.v[2 * k + 1], total, rd, ctx, w,
                                  seen, &q, m);
            }
        }
    }
    if (rc) {
        m->depth_ok = m->depth_bad = 0;
        m->born = m->hash_ok = 0;
    }
    if (q.v)
        filsys_free(FILSYS_AL_SCRATCH, q.v, q.cap * 2 * sizeof *q.v);
    if (seen)
        filsys_free(FILSYS_AL_SCRATCH, seen, seensize);
    if (w)
        filsys_free(FILSYS_AL_SCRATCH, w, sizeof *w);
    return rc;
}

typedef struct {
    uint8_t sb[FFS_SBREAD], cg[CG_DEEP], tab[GEN_PEEK];
    ffs_verdict v;
    ffs_cgmarks none;
} ffs_deepbuf;

/* Read every group: its header, its inode table's generation numbers, its
 * backup superblock; then walk the tree. */
static void ffs_deep(const ffs_state *f, const byte_order_ops_t *bo, uint64_t size,
                     const uint8_t *sb, ffs_reader rd, void *ctx, ffs_cgmarks *m,
                     uint16_t *dirblk) {
    ffs_deepbuf *b = f->oldcg ? NULL : filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 0);
    unsigned allow = FLM_ALL;
    int copies = 0;
    for (uint32_t c = 0; b && c < f->ncg; c++) {
        uint64_t start = ffs_group_at(f, c);
        int cg = !rd(ctx, b->cg, CG_DEEP, (start + f->cblkno) * f->fsize);
        if (cg && (int)bo->get32(b->cg + CG_NCLUSTERBLKS) > 0 && m->clusters == 0)
            m->clusters = (int)bo->get32(b->cg + CG_NCLUSTERBLKS);
        /* UFS2 writes an inode block when first used: the rest is what the
         * disk held before */
        uint64_t inodes = f->ipg;
        if (f->ufs2)
            inodes = cg && bo->get32(b->cg + CG_INITEDIBLK) <= f->ipg
                         ? bo->get32(b->cg + CG_INITEDIBLK) : 0;
        uint64_t bytes = inodes * f->dinosize;
        for (uint64_t off = 0; off < bytes; off += GEN_PEEK) {
            size_t n = bytes - off < GEN_PEEK ? (size_t)(bytes - off) : GEN_PEEK;
            if (rd(ctx, b->tab, n, (start + f->iblkno) * f->fsize + off))
                break;
            ffs_genmarks(f, bo, b->tab, n, m);
        }
        const uint8_t *s = b->sb;
        if (!rd(ctx, b->sb, FFS_SBREAD, (start + f->sblkno) * f->fsize) &&
            bo->get32(s + SB_MAGIC) == bo->get32(sb + SB_MAGIC) &&
            bo->get32(s + SB_NCG) == f->ncg && bo->get32(s + SB_IPG) == f->ipg &&
            bo->get32(s + SB_FPG) == f->fpg && bo->get32(s + SB_FSIZE) == f->fsize) {
            memset(&b->none, 0, sizeof b->none);
            b->none.last_ncyl = b->none.clusters = -1;
            ffs_classify(s, bo, f->ufs2, f->oldcg, &b->none, &b->v);
            if (!b->v.conflict) {
                allow &= b->v.allow;
                copies++;
            }
        }
    }
    if (copies)
        m->backup_allow = (int)allow;
    if (b)
        filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    /* old volumes: the walk is only for NeXT's directory blocks */
    if (!f->oldcg || *dirblk != 1024)
        (void)ffs_walk(f, bo, size, rd, ctx, m, dirblk);
}

/* Keep the superblock and summaries, for writing and checking.  The block
 * size and size of the volume are set.  A volume whose groups cannot be read
 * opens read-only, and is not checked. */
static int ffs_load(filsys_edition_t *fs, const uint8_t *sb) {
    ffs_state *f = &fs->ffs;
    const char *why = fs->readonly ? ffs_no_maps(fs, sb) : ffs_unwritable(fs, sb);
    if (why) {
        fs->desc.nocheck = 1;
        if (fs->readonly && !fs->desc.repair)
            return 0;
        if (!fs->quiet) printf("ufs: not %s: %s\n", fs->readonly ? "checkable" : "writable", why);
        return -EROFS;
    }
    f->sb = filsys_alloc(FILSYS_AL_MOUNT, FFS_SBREAD, 0);
    f->cs = filsys_alloc(FILSYS_AL_MOUNT, f->cssize, 0);
    if (!f->sb || !f->cs)
        return -ENOMEM;
    memcpy(f->sb, sb, FFS_SBREAD);
    /* Solaris keeps its log in blocks no inode names (ufs_log.h).  Its
     * fs_logbno is a sector (the multi-terabyte form's, a fragment, has a
     * magic number of its own, not read here). */
    f->sunlog = 0;
    f->solaris = ffs_solaris(sb, fs->desc.bo, f->ufs2) != 0;
    uint32_t shift = fs->desc.bo->get32(sb + SB_FSBTODB);
    if (shift < 17 && f->solaris) {
        f->fsbtodb = (uint8_t)shift;
        f->sunlog = fs->desc.bo->get32(sb + SB_SUNLOGBNO) >> shift;
    }
    if (f->solaris && ffs_unrolled(sb, fs->desc.bo) && !fs->quiet)
        printf("ufs: the log is not rolled: what was last written may be missing\n");
    return ffs_bytes(fs, f->cs, f->cssize, (uint64_t)f->csaddr * f->fsize);
}

void ffs_forget(filsys_edition_t *fs) {
    if (fs->ffs.sb)
        filsys_free(FILSYS_AL_MOUNT, fs->ffs.sb, FFS_SBREAD);
    if (fs->ffs.cs)
        filsys_free(FILSYS_AL_MOUNT, fs->ffs.cs, fs->ffs.cssize);
    fs->ffs.sb = fs->ffs.cs = NULL;
}

static int ffs_fail(filsys_edition_t *fs, int err) {
    ffs_forget(fs);
    filsys_host_detach(fs);
    filsys_io_release(fs);
    return err;
}

static int walk_open(void *ctx, uint8_t *buf, size_t n, uint64_t off) {
    return ffs_bytes(ctx, buf, n, off);
}

/* Judge whose volume this is from the superblock `sb` and the marks `m` of the
 * groups and root; where that leaves more than one system, or `all` is given,
 * read every group and the whole tree and judge again.  A system named before
 * the open is taken instead, unless the format rules it out (-EPERM); then the
 * volume is read through only where its directory block size needs it (the
 * old groups of NeXT).  Kept in fs->ffs. */
static int ffs_whose(filsys_edition_t *fs, const uint8_t *sb, uint64_t size,
                      ffs_cgmarks *m, int all) {
    ffs_state *f = &fs->ffs;
    uint8_t maybe = 0;
    f->flavor = (uint8_t)ffs_judge(f, fs->desc.bo, sb, m, NULL, 0, &f->format, &maybe);
    const unsigned named = fs->desc.system;
    if (all || ((maybe & (maybe - 1)) && (!named || f->oldcg))) {
        ffs_deep(f, fs->desc.bo, size, sb, walk_open, fs, m, &f->dirblk);
        f->flavor = (uint8_t)ffs_judge(f, fs->desc.bo, sb, m, NULL, 0, &f->format,
                                       &maybe);
    }
    if (named) {
        if (!(f->format & (1u << named))) {
            f->ruled_out = 1;
            return -EPERM;
        }
        f->flavor = (uint8_t)named;
        f->format = maybe = (uint8_t)(1u << named);
    }
    f->maybe = maybe;
    f->depth_ok = m->depth_ok;
    f->depth_bad = m->depth_bad;
    f->born = m->born;
    f->hash_ok = m->hash_ok;
    f->gens = m->gens;
    f->gens_high = m->gens_high;
    f->backup_allow = (uint8_t)m->backup_allow;
    f->root_marks = m->root;
    f->last_ncyl = m->last_ncyl;
    f->cg0_clusters = m->clusters;
    return 0;
}

/* Read all of an open volume for its marks, settled or not: what findfs -V
 * shows. */
void ffs_examine(filsys_edition_t *fs) {
    const ffs_state *f = &fs->ffs;
    if (!f->sb)
        return;
    ffs_cgmarks m = { .last_ncyl = f->last_ncyl, .clusters = f->cg0_clusters,
                      .root = f->root_marks };
    (void)ffs_whose(fs, f->sb, fs->fsize, &m, 1);
}

/* Take on the superblock `sb`: the sizes, and what writing and checking keep.
 * The byte order is the descriptor's. */
static int ffs_bind_with(filsys_edition_t *fs, const uint8_t *sb,
        uint8_t *h0, uint8_t *hl) {
    uint32_t bsize = 0;
    filsys_bno_t size = 0;
    const char *why = NULL;
    uint32_t at = fs->ffs.sbloc ? fs->ffs.sbloc : sb_places(fs->desc.magic)[0];
    if (ffs_decode(sb, fs->desc.bo, fs->desc.magic, at, &fs->ffs, &bsize, &size, &why))
        return -EINVAL;
    fs->desc.bsize = bsize;
    fs->desc.nindir = bsize / fs->desc.daddr_wid;
    fs->fsize = size;
    fs->maxino = fs->ffs.ncg * fs->ffs.ipg - 1;
    fs->time = fs->ffs.time;
    fs->fmod = sb[SB_CLEAN] != 1;
    int whose;
    {   /* whose volume it is, which decides how it is read and written */
        ffs_state *f = &fs->ffs;
        int ok0 = ffs_bytes(fs, h0, CG_PEEK, (uint64_t)f->cblkno * f->fsize) == 0;
        int okl = f->ncg && ffs_bytes(fs, hl, CG_PEEK,
                      ((uint64_t)(f->ncg - 1) * f->fpg + f->cblkno) * f->fsize) == 0;
        ffs_cgmarks m;
        ffs_cgmarks_of(f, fs->desc.bo, ok0 ? h0 : NULL, okl ? hl : NULL, &m);
        uint8_t *ino = filsys_alloc(FILSYS_AL_SCRATCH, ROOT_BUF, 0);
        uint8_t *dir = ino ? ino + ROOT_PEEK : NULL;
        if (ino && ffs_bytes(fs, ino, ROOT_PEEK, (uint64_t)f->iblkno * f->fsize) == 0) {
            uint64_t dat = ffs_root_dir_at(f, fs->desc.bo, ino, size);
            int okd = dat && ffs_bytes(fs, dir, ROOT_DIRPEEK, dat * f->fsize) == 0;
            m.root = ffs_rootmarks(f, fs->desc.bo, ino, okd ? dir : NULL);
            /* NeXT's groups are 4.2BSD's, whose root is not peeked at above */
            const uint8_t *root = ino + FFS_ROOTINO * f->dinosize;
            uint64_t at1 = fs->desc.bo->get32(root + di1.db);
            if (!f->newfmt && !f->ufs2 && f->fsize >= 1024 && at1 && at1 < size &&
                (fs->desc.bo->get16(root + DI_MODE) & 0170000) == 0040000 &&
                ffs_bytes(fs, dir, 1024, at1 * f->fsize) == 0 &&
                ffs_next_dirs(fs->desc.bo, dir))
                f->dirblk = 1024;
        }
        if (ino)
            filsys_free(FILSYS_AL_SCRATCH, ino, ROOT_BUF);
        whose = ffs_whose(fs, sb, size, &m, 0);
    }
    if (whose)
        return whose;
    int rc = ffs_load(fs, sb);
    if (rc == 0)
        ffs_find_journal(fs, sb);
    return rc;
}

int ffs_bind(filsys_edition_t *fs, const uint8_t *sb) {
    struct {
        uint8_t h0[CG_PEEK];
        uint8_t hl[CG_PEEK];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = ffs_bind_with(fs, sb, b->h0, b->hl);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* A directory has been given its ".." (made, or moved): FreeBSD keeps in
 * every directory's inode its depth below the root, one more than its
 * parent's (ufs_vnops.c, ufs_mkdir and ufs_rename), and its fsck asks to
 * start tracking depths when a directory below the root has 0.  Volumes of
 * the other systems have no such field. */
static int ffs_note_parent_with(filsys_edition_t *fs, uint32_t dir, uint32_t parent,
        uint8_t *pdi, uint8_t *di) {
    if (fs->ffs.format != 1u << FILSYS_FLAVOR_FREEBSD || dir == FFS_ROOTINO)
        return 0;
    int at = fs->ffs.ufs2 ? DI2_DIRDEPTH : DI1_DIRDEPTH;
    int rc = ffs_dinode(fs, parent, pdi);
    if (rc)
        return rc;
    rc = ffs_dinode(fs, dir, di);
    if (rc)
        return rc;
    fs->desc.bo->put32(di + at, fs->desc.bo->get32(pdi + at) + 1);
    return ffs_dinode_put(fs, dir, di);
}

int ffs_note_parent(filsys_edition_t *fs, uint32_t dir, uint32_t parent) {
    struct {
        uint8_t pdi[FFS_DINODE];
        uint8_t di[FFS_DINODE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = ffs_note_parent_with(fs, dir, parent, b->pdi, b->di);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* Write the root inode of a volume being made, before its groups exist to
 * count it in. */
static int ffs_put_root_with(filsys_edition_t *fs, const filsys_inode_t *ip,
        uint8_t *di) {
    const byte_order_ops_t *bo = fs->desc.bo;
    int rc = ffs_dinode(fs, ip->ino, di);
    if (rc)
        return rc;
    const struct diform *d = dif(fs);
    bo->put16(di + DI_MODE, (uint16_t)ip->mode);
    bo->put16(di + DI_NLINK, (uint16_t)ip->nlink);
    put64(bo, di + d->size, ip->size);
    put_time(fs, di, d->atime, d->atimens, ip->atime, ip->atime_nsec);
    put_time(fs, di, d->mtime, d->mtimens, ip->mtime, ip->mtime_nsec);
    put_time(fs, di, d->ctime, d->ctimens, ip->ctime, ip->ctime_nsec);
    if (fs->ffs.ufs2) {
        put64(bo, di + d->db, ip->addr[0]);
        put64(bo, di + d->blocks, (fs->ffs.fsize / FFS_SECTOR) >> fs->ffs.devshift);
        bo->put32(di + DI2_BLKSIZE, fs->desc.bsize);
        put_time(fs, di, DI2_BTIME, DI2_BIRTHNS, ip->ctime, ip->ctime_nsec);
    } else {
        bo->put32(di + d->db, (uint32_t)ip->addr[0]);
        bo->put32(di + d->blocks, (fs->ffs.fsize / FFS_SECTOR) >> fs->ffs.devshift);
    }
    return ffs_dinode_put(fs, ip->ino, di);
}

int ffs_put_root(filsys_edition_t *fs, const filsys_inode_t *ip) {
    struct {
        uint8_t di[FFS_DINODE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = ffs_put_root_with(fs, ip, b->di);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* fsck's notes on the marks: whether the tells agree, and whether what the
 * volume's own system's fsck insists on is there.  Notes only: nothing here
 * is wrong with the volume's contents.  Returns how many tells disagree. */
static int ffs_check_marks_with(filsys_edition_t *fs,
        char *text, ffs_verdict *v) {
    const ffs_state *f = &fs->ffs;
    const byte_order_ops_t *bo = fs->desc.bo;
    ffs_cgmarks m = { f->last_ncyl, f->cg0_clusters, f->root_marks,
                      f->gens, f->gens_high, f->depth_ok, f->depth_bad,
                      f->born, f->hash_ok, f->backup_allow };
    if (!f->sb || f->oldcg)
        return 0;
    ffs_classify(f->sb, bo, f->ufs2, f->oldcg, &m, v);
    int bad = 0;
    if (v->conflict) {
        ffs_verdict_text(v, text, 352);
        if (!fs->quiet) printf("note: the superblock carries the marks of more than one system: %s\n", text);
        bad++;
    }
    /* clusters: the summary's size says whether the groups keep cluster maps */
    if (m.clusters >= 0 && (f->contigsumsize != 0) != (m.clusters != 0)) {
        if (!fs->quiet) printf("note: fs_contigsumsize is %u but group 0 counts %d cluster blocks\n",
               (unsigned)f->contigsumsize, m.clusters);
        bad++;
    }
    /* what each system's fsck holds the volume to */
    int one = !(v->allow & (v->allow - 1));
    if (one && f->flavor == FILSYS_FLAVOR_OPENBSD && f->ufs2 &&
        (bo->get32(f->sb + SB_CPG) != 1 || bo->get32(f->sb + SB_POSTBLFORMAT) != 1 ||
         bo->get32(f->sb + SB_NRPOS) != 1)) {
        if (!fs->quiet) printf("note: OpenBSD's fsck wants fs_cpg, fs_postblformat and fs_nrpos 1 in "
               "a UFS2 volume\n");
        bad++;
    }
    if (one && !f->ufs2 && m.last_ncyl >= 0 && bo->get32(f->sb + SB_CPG) == 1) {
        int want = f->flavor == FILSYS_FLAVOR_FREEBSD ||
                   f->flavor == FILSYS_FLAVOR_FREEBSD22 ||
                   f->flavor == FILSYS_FLAVOR_FREEBSD45 ? 1 :
                   f->flavor == FILSYS_FLAVOR_OPENBSD ? 0 :
                   f->flavor == FILSYS_FLAVOR_NETBSD ?
                       (f->sb[SB_OLDFLAGS] & OLDFLAGS_UPDATED ? 1 : 0) : -1;
        if (want >= 0 && m.last_ncyl != want)
            if (!fs->quiet) printf("note: the last group counts %d cylinders where %s's fsck "
                   "expects %d\n", m.last_ncyl, flavor_text(f->flavor), want);
    }
    return bad;
}

int ffs_check_marks(filsys_edition_t *fs) {
    struct {
        char text[352];
        ffs_verdict v;
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return 0;
    int rc = ffs_check_marks_with(fs, b->text, &b->v);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int ffs_open(filsys_edition_t *fs, const char *path, int readonly,
                    const filsys_desc_t *proto, uint64_t offset) {
    int bound = fs->io_state != NULL;
    if (&fs->desc != proto)
        fs->desc = *proto;
    fs->readonly = readonly;
    fs->base = bound ? 0 : offset;
    if (!bound) {
        int rc = filsys_host_attach(fs, path, readonly);
        if (rc)
            return rc;
    }
    uint8_t *sb = filsys_alloc(FILSYS_AL_SCRATCH, FFS_SBREAD, 0);
    if (!sb)
        return ffs_fail(fs, -ENOMEM);
    uint32_t bsize = 0;
    filsys_bno_t size = 0;
    const char *why = NULL;
    int rc = -EINVAL;
    uint32_t at = 0;
    for (const uint32_t *p = sb_places(fs->desc.magic); *p && rc; p++)
        if (ffs_bytes(fs, sb, FFS_SBREAD,
                      fs->desc.sbat ? fs->desc.sbat : *p) == 0 &&
            ffs_decode(sb, fs->desc.bo, fs->desc.magic, *p, &fs->ffs, &bsize,
                       &size, &why) == 0) {
            rc = 0;
            at = *p;
        }
    if (rc) {
        filsys_free(FILSYS_AL_SCRATCH, sb, FFS_SBREAD);
        return ffs_fail(fs, rc);
    }

    /* The volume has to be all there. */
    uint64_t rawsize = 0;
    int sized = bound || filsys_dev_size(fs->fd, &rawsize) == 0;
    uint64_t end = fs->base + size * fs->ffs.fsize;
    if (!sized || (bound ? end > fs->imgsize : !filsys_fits_image(end, rawsize))) {
        filsys_free(FILSYS_AL_SCRATCH, sb, FFS_SBREAD);
        return ffs_fail(fs, -EINVAL);
    }
    if (!bound)
        fs->imgsize = end > rawsize ? end : rawsize;

    fs->ffs.sbloc = at;
    rc = ffs_bind(fs, sb);
    filsys_free(FILSYS_AL_SCRATCH, sb, FFS_SBREAD);
    /* From a copy: a repair writes it back in the superblock's own place,
     * with totals recounted, the copy's being old. */
    if (!rc && fs->desc.sbat && !readonly) {
        fs->ffs.dirty = 1;
        fs->fmod = 1;
    }
    return rc ? ffs_fail(fs, rc) : 0;
}

static int ffs_close(filsys_edition_t *fs) {
    int rc = ffs_flush(fs);
    ffs_forget(fs);
    if (fs->fd >= 0 || fs->io_state)
        filsys_host_detach(fs);
    filsys_io_release(fs);
    filsys_scratch_free(fs);
    return rc;
}

static int ffs_probe_with(filsys_edition_t *fmt, const filsys_io_t *io, uint64_t base,
                     int bsize, uint64_t nbytes, filsys_probe_t *res,
        uint8_t *h0, uint8_t *hl, ffs_state *f) {
    (void)bsize;
    res->marks[0] = 0;
    uint32_t magic = fmt->desc.magic;
    uint8_t *sb = filsys_alloc(FILSYS_AL_SCRATCH, FFS_SBREAD, 0);
    if (!sb)
        return 0;
    int found = 0;
    uint32_t bs = 0;
    filsys_bno_t size = 0;
    const char *why = NULL;
    for (const uint32_t *p = sb_places(magic); *p && !found; p++) {
        if (base + *p + FFS_SBREAD > nbytes ||
            io->read(fmt, sb, FFS_SBREAD, (off_t)(base + *p)) != 0)
            continue;
        const byte_order_ops_t *bo =
            ffs_magic_is(bo_le.get32(sb + SB_MAGIC), magic) ? &bo_le :
            ffs_magic_is(bo_be.get32(sb + SB_MAGIC), magic) ? &bo_be : NULL;
        /* A UFS2 superblock found elsewhere than where it says it belongs is
         * a copy (with 64 KB blocks a group's copy can sit at 65536): look on. */
        if (bo && magic == FFS_UFS2_MAGIC && get64(bo, sb + SB_SBLOCKLOC) != *p)
            continue;
        if (bo) {
            filsys_probe_class(res, magic == FFS_UFS2_MAGIC ? FILSYS_CLASS_UFS2
                                                          : FILSYS_CLASS_UFS1);
            res->byteorder = bo == &bo_le ? "le" : "be";
            res->bitmap = 1;
            res->conf = FILSYS_PROBE_MAGIC;
            if (ffs_decode(sb, bo, magic, *p, f, &bs, &size, &why)) {
                res->why = why;
                found = 2;
            } else if (base + size * f->fsize > nbytes) {
                res->why = "the volume is longer than the image";
                found = 2;
            } else {
                /* findfs reckons the end as fsize * blocksize */
                res->blocksize = f->fsize;
                res->fsize = size;
                uint64_t at0 = base + (uint64_t)f->cblkno * f->fsize;
                uint64_t atl = base + ((uint64_t)(f->ncg ? f->ncg - 1 : 0) * f->fpg + f->cblkno) * f->fsize;
                int ok0 = f->ncg && at0 + CG_PEEK <= nbytes &&
                          io->read(fmt, h0, CG_PEEK, (off_t)at0) == 0;
                int okl = f->ncg && atl + CG_PEEK <= nbytes &&
                          io->read(fmt, hl, CG_PEEK, (off_t)atl) == 0;
                ffs_cgmarks m;
                ffs_cgmarks_of(f, bo, ok0 ? h0 : NULL, okl ? hl : NULL, &m);
                uint8_t *ino = filsys_alloc(FILSYS_AL_SCRATCH, ROOT_BUF, 0);
                uint8_t *dir = ino ? ino + ROOT_PEEK : NULL;
                uint64_t ati = base + (uint64_t)f->iblkno * f->fsize;
                if (ino && ati + ROOT_PEEK <= nbytes &&
                    io->read(fmt, ino, ROOT_PEEK, (off_t)ati) == 0) {
                    uint64_t at = ffs_root_dir_at(f, bo, ino, size);
                    uint64_t atd = base + at * f->fsize;
                    int okd = at && atd + ROOT_DIRPEEK <= nbytes &&
                              io->read(fmt, dir, ROOT_DIRPEEK, (off_t)atd) == 0;
                    m.root = ffs_rootmarks(f, bo, ino, okd ? dir : NULL);
                }
                if (ino)
                    filsys_free(FILSYS_AL_SCRATCH, ino, ROOT_BUF);
                res->note = ffs_note(f, ffs_judge(f, bo, sb, &m, res->marks,
                                                   sizeof res->marks, NULL,
                                                   &res->systems));
                if (ffs_solaris(sb, bo, f->ufs2)) {
                    res->note = ffs_unrolled(sb, bo)
                                    ? "Solaris form, read-only, log not rolled"
                                    : "Solaris form, read-only";
                    res->readonly = 1;
                    res->systems = 0;
                    memcpy(res->marks, "Solaris: fs_state goes with fs_time", 36);
                }
                found = 1;
            }
        }
    }
    filsys_free(FILSYS_AL_SCRATCH, sb, FFS_SBREAD);
    return found;
}

static int ffs_probe(filsys_edition_t *fmt, const filsys_io_t *io, uint64_t base,
                     int bsize, uint64_t nbytes, filsys_probe_t *res) {
    struct {
        uint8_t h0[CG_PEEK];
        uint8_t hl[CG_PEEK];
        ffs_state f;
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return 0;
    int rc = ffs_probe_with(fmt, io, base, bsize, nbytes, res, b->h0, b->hl, &b->f);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int ffs_ialloc(filsys_edition_t *fs, uint32_t *ino) {
    return fs->desc.alloc->ialloc(fs, ino);
}

static void ffs_ifree(filsys_edition_t *fs, uint32_t ino) {
    fs->desc.alloc->ifree(fs, ino);
}

static uint32_t ffs_blocksize(const filsys_desc_t *d) {
    return d->bsize;
}

static void ffs_statfs(filsys_edition_t *fs, filsys_statfs_t *st) {
    const ffs_state *f = &fs->ffs;
    /* In fragments, as statvfs's f_frsize. */
    st->bsize = f->fsize;
    st->blocks = f->dsize;
    st->bfree = (uint64_t)f->nbfree * f->frag + f->nffree;
    uint64_t reserve = filsys_div((uint64_t)f->dsize * f->minfree, 100);
    st->bavail = st->bfree > reserve ? st->bfree - reserve : 0;
    st->files = (uint64_t)fs->maxino + 1;
    st->ffree = f->nifree;
}

static uint32_t ffs_maxino(filsys_edition_t *fs) {
    return fs->maxino;
}

/* The checker's data area is the whole volume, in fragments. */
/* Each system's major() and minor():
 *   4.4BSD, FreeBSD and DragonFly   major bits 8-15, minor the rest, in place
 *                                   (FreeBSD 12's 64-bit form agrees below 2^32)
 *   OpenBSD                         minor's high bits shifted down over major
 *   NetBSD                          12 bits of major, 20 of minor
 *   Solaris (ufs_iget, sysmacros.h) SVR3's 7 and 8 bits, or 14 and 18 */
static void ffs_devnum(const filsys_edition_t *fs, uint64_t w,
                       uint32_t *major, uint32_t *minor) {
    if (fs->ffs.solaris) {
        uint32_t top = (uint32_t)w & 0xffff0000u;
        if (!top || top == 0xffff0000u) {
            *major = (uint32_t)(w >> 8) & 0x7f;
            *minor = (uint32_t)w & 0xff;
        } else {
            *major = (uint32_t)w >> 18;
            *minor = (uint32_t)w & 0x3ffff;
        }
        return;
    }
    switch (fs->ffs.flavor) {
    case FILSYS_FLAVOR_OPENBSD:
        *major = (uint32_t)(w >> 8) & 0xff;
        *minor = (uint32_t)((w & 0xff) | ((w & 0xffff0000u) >> 8));
        break;
    case FILSYS_FLAVOR_NETBSD:
        *major = (uint32_t)((w & 0x000fff00u) >> 8);
        *minor = (uint32_t)(((w & 0xfff00000u) >> 12) | (w & 0xff));
        break;
    default:
        *major = (uint32_t)(((w >> 32) & 0xffffff00u) | ((w >> 8) & 0xff));
        *minor = (uint32_t)(((w >> 24) & 0xff00u) | (w & 0xffff00ffu));
    }
}

/* The word for a device: ffs_devnum() the other way.  A number past a byte of
 * each is written only on a volume known to be one system's; below that all of
 * them write the same.  Past 32 bits only FreeBSD's UFS2 holds it, FreeBSD
 * 12's dev_t being 64.  (Solaris's volumes are never written.) */
static int ffs_devword(const filsys_edition_t *fs, uint32_t major,
                       uint32_t minor, uint64_t *word) {
    if ((major > 0xff || minor > 0xff) &&
        (!fs->ffs.maybe || (fs->ffs.maybe & (fs->ffs.maybe - 1))))
        return -EINVAL;
    uint64_t w;
    if (fs->ffs.flavor == FILSYS_FLAVOR_OPENBSD)
        w = (major & 0xff) << 8 | (minor & 0xff) | (minor & 0xffff00) << 8;
    else if (fs->ffs.flavor == FILSYS_FLAVOR_NETBSD)
        w = (major << 8 & 0x000fff00u) | (minor << 12 & 0xfff00000u) |
            (minor & 0xff);
    else
        w = (uint64_t)(major & 0xffffff00u) << 32 | (major & 0xff) << 8 |
            (uint64_t)(minor & 0xff00u) << 24 | (minor & 0xffff00ffu);
    if (w > 0xffffffffu &&
        !(fs->ffs.ufs2 && fs->ffs.flavor == FILSYS_FLAVOR_FREEBSD))
        return -EINVAL;
    uint32_t a, b;
    ffs_devnum(fs, w, &a, &b);          /* does the word say what was asked? */
    if (a != major || b != minor)
        return -EINVAL;
    *word = w;
    return 0;
}

static filsys_bno_t ffs_data_start(filsys_edition_t *fs) {
    (void)fs;
    return 0;
}

static filsys_bno_t ffs_data_end(filsys_edition_t *fs) {
    return fs->fsize;
}

static const struct filsys_inode_ops inode_ffs = {
    .read_inode  = ffs_read_inode,
    .write_inode = ffs_write_inode,
    .bmap        = filsys_bmap,
    .inode_state = ffs_inode_state,
    .allocated_blocks = ffs_allocated,
    .inline_read = ffs_inline_read,
    .inline_write = ffs_inline_write,
    .widen_tail = ffs_widen_tail,
    .trim_tail = ffs_trim_tail,
    .drop_tail = ffs_drop_tail,
    .free_run = ffs_free_run,
    .grow_tail = ffs_grow_tail,
    .mark_extra = ffs_mark_extra,
};

const struct filsys_ops ffs_ops = {
    .name        = "ufs",
    .dir         = &dir_ffs,
    .inode       = &inode_ffs,
    .blocksize   = ffs_blocksize,
    .probe       = ffs_probe,
    .open        = ffs_open,
    .close       = ffs_close,
    .sync        = ffs_flush,
    .verify      = ffs_verify_hashes,
    .mark_dirty  = ffs_mark_dirty,
    .mark_clean  = ffs_mark_clean,
    .read_block  = ffs_read_block,
    .write_block = ffs_write_block,
    .blk_get     = ffs_read_block,
    .blk_put     = ffs_write_block,
    .ialloc      = ffs_ialloc,
    .ifree       = ffs_ifree,
    .check       = filsys_check_op,
    .is_clean    = filsys_is_clean,
    .maxino      = ffs_maxino,
    .data_start  = ffs_data_start,
    .data_end    = ffs_data_end,
    .walk_free   = ffs_walk_free,
    .makefree    = ffs_makefree,
    .block_units = ffs_block_units,
    .claim_meta  = ffs_claim_meta,
    .devnum      = ffs_devnum,
    .devword     = ffs_devword,
    .statfs      = ffs_statfs,
    .max_file    = ffs_max_file,
};

/* The systems that may have made the open volume: the open has read all of it
 * where its superblock left more than one. */
unsigned ffs_survey(filsys_edition_t *fs) {
    return fs->ffs.sb ? fs->ffs.maybe : 0;
}
