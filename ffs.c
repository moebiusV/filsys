/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* ffs.c - the Berkeley Fast File System, UFS1: superblock, cylinder-group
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
    FFS_SBREAD = 1536,          /* sectors holding the fields used here */
    FFS_DINODE = 256,           /* room for the larger of the inode forms */
    FFS_SECTOR = 512,
};

/* Superblock field offsets. */
enum {
    SB_SBLKNO = 8, SB_DBLKNO = 20, SB_IBLKNO = 16, SB_CGOFFSET = 24, SB_CGMASK = 28,
    SB_TIME = 32, SB_SIZE = 36, SB_DSIZE = 40, SB_NCG = 44, SB_BSIZE = 48,
    SB_FSIZE = 52, SB_FRAG = 56, SB_MINFREE = 60, SB_INOPB = 120,
    SB_IPG = 184, SB_FPG = 188, SB_NBFREE = 196, SB_NIFREE = 200,
    SB_NFFREE = 204, SB_MAXSYMLINKLEN = 1320, SB_INODEFMT = 1324,
    SB_CBLKNO = 12, SB_NDIR = 192, SB_CSADDR = 152, SB_CSSIZE = 156,
    SB_CGSIZE = 160, SB_FMOD = 208, SB_CLEAN = 209, SB_OLDFLAGS = 211,
    SB_CSTOTAL64 = 1008, SB_TIME64 = 1072, SB_SNAPINUM = 1116,
    SB_NSNAP = 20, SB_FLAGS = 1308, SB_CONTIGSUMSIZE = 1316,
    SB_POSTBLFORMAT = 1356,
    OLDFLAGS_UPDATED = 0x80,    /* the later fields are kept too */
    /* flags that do not stop writing: unclean (checked by fs_clean),
     * soft updates, ACLs, multilabel, updated, trim */
    FLAGS_HARMLESS = 0x01 | 0x02 | 0x10 | 0x20 | 0x80 | 0x400,
    FLAGS_NEEDSFSCK = 0x04,     /* fsck may open it; writing clears it */
    SB_MAGIC = FFS_MAGIC_OFF - FFS_SBOFF,
};

/* Inode field offsets. */
enum {
    DI_MODE = 0, DI_NLINK = 2, DI_UID16 = 4, DI_GID16 = 6, DI_SIZE = 8,
    DI_ATIME = 16, DI_MTIME = 24, DI_CTIME = 32, DI_DB = 40,
    DI_ATIMENS = 20, DI_MTIMENS = 28, DI_CTIMENS = 36,
    DI_BLOCKS = 104, DI_GEN = 108, DI_UID = 112, DI_GID = 116,
};

/* A 64-bit field: two words in the volume's byte order, which also orders
 * them.  (4.2BSD's quad on the VAX and the big-endian ports reads the same.) */
static uint64_t get64(const byte_order_ops_t *bo, const uint8_t *p) {
    uint64_t a = bo->get32(p), b = bo->get32(p + 4);
    return bo == &bo_be ? a << 32 | b : b << 32 | a;
}

static int power_of_2(uint32_t v) {
    return v && !(v & (v - 1));
}

/* Decode the superblock `sb` in byte order `bo` into `f`, and the block size
 * and size in fragments.  0, or -1 with *why. */
static int ffs_decode(const uint8_t *sb, const byte_order_ops_t *bo,
                      ffs_state *f, uint32_t *bsize, filsys_bno_t *size,
                      const char **why) {
    uint32_t (*get32)(const uint8_t *) = bo->get32;
    if (get32(sb + SB_MAGIC) != FFS_UFS1_MAGIC) {
        *why = "no UFS1 magic";
        return -1;
    }
    memset(f, 0, sizeof *f);
    *bsize = get32(sb + SB_BSIZE);
    *size = get32(sb + SB_SIZE);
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
    f->dsize = get32(sb + SB_DSIZE);
    f->minfree = get32(sb + SB_MINFREE);
    f->nbfree = get32(sb + SB_NBFREE);
    f->nifree = get32(sb + SB_NIFREE);
    f->nffree = get32(sb + SB_NFFREE);
    f->time = get32(sb + SB_TIME);
    f->cblkno = get32(sb + SB_CBLKNO);
    f->cgsize = get32(sb + SB_CGSIZE);
    f->csaddr = get32(sb + SB_CSADDR);
    f->cssize = get32(sb + SB_CSSIZE);
    f->ndir = get32(sb + SB_NDIR);
    f->sbloc = FFS_SBOFF;
    f->dinosize = 128;
    f->contigsumsize = get32(sb + SB_CONTIGSUMSIZE);
    if (f->contigsumsize > 16)
        f->contigsumsize = 0;   /* a 4.2 volume has something else there */
    f->newfmt = get32(sb + SB_INODEFMT) == 2;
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
        (uint64_t)f->ncg * f->ipg > 0xffffffffu || !*size ||
        *size > (uint64_t)f->ncg * f->fpg ||
        *size <= (uint64_t)(f->ncg - 1) * f->fpg ||
        f->maxsymlinklen > (FILSYS_NADDR * 4)) {
        *why = "cylinder group geometry does not add up";
        return -1;
    }
    return 0;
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
static int ffs_dinode(filsys_edition_t *fs, uint32_t ino, uint8_t *di) {
    uint64_t off;
    int rc = ffs_iaddr(fs, ino, &off);
    if (rc)
        return rc;
    uint8_t sec[FFS_SECTOR];
    if (ffs_bytes(fs, sec, sizeof sec, off & ~(uint64_t)(FFS_SECTOR - 1)))
        return -EIO;
    memcpy(di, sec + (off & (FFS_SECTOR - 1)), fs->ffs.dinosize);
    return 0;
}

static int ffs_dinode_put(filsys_edition_t *fs, uint32_t ino, const uint8_t *di) {
    uint64_t off;
    int rc = ffs_iaddr(fs, ino, &off);
    if (rc)
        return rc;
    uint8_t sec[FFS_SECTOR];
    uint64_t at = off & ~(uint64_t)(FFS_SECTOR - 1);
    if (ffs_bytes(fs, sec, sizeof sec, at))
        return -EIO;
    memcpy(sec + (off & (FFS_SECTOR - 1)), di, fs->ffs.dinosize);
    return ffs_put(fs, sec, sizeof sec, at);
}

/* A newly allocated inode: all zero but the next generation number. */
int ffs_clear_inode(filsys_edition_t *fs, uint32_t ino) {
    uint8_t di[FFS_DINODE];
    int rc = ffs_dinode(fs, ino, di);
    if (rc)
        return rc;
    uint32_t gen = fs->desc.bo->get32(di + DI_GEN) + 1;
    memset(di, 0, sizeof di);
    fs->desc.bo->put32(di + DI_GEN, gen ? gen : 1);
    return ffs_dinode_put(fs, ino, di);
}

/* Is this a symlink whose target is in the inode, where the addresses go? */
static int ffs_short_link(const filsys_edition_t *fs, const uint8_t *di) {
    return (fs->desc.bo->get16(di + DI_MODE) & fs->desc.ifmt) == fs->desc.iflnk &&
           get64(fs->desc.bo, di + DI_SIZE) < fs->ffs.maxsymlinklen;
}

static uint64_t ffs_max_file(const filsys_desc_t *d) {
    uint64_t n = d->nindir;
    return (d->ndaddr + n + n * n + n * n * n) * (uint64_t)d->bsize;
}

static int ffs_read_inode(filsys_edition_t *fs, uint32_t ino, filsys_inode_t *ip) {
    uint8_t di[FFS_DINODE];
    int rc = ffs_dinode(fs, ino, di);
    if (rc)
        return rc;
    uint16_t (*get16)(const uint8_t *) = fs->desc.bo->get16;
    uint32_t (*get32)(const uint8_t *) = fs->desc.bo->get32;
    memset(ip, 0, sizeof *ip);
    ip->ino = ino;
    ip->mode = get16(di + DI_MODE);
    ip->nlink = (int16_t)get16(di + DI_NLINK);
    ip->uid = fs->ffs.newfmt ? get32(di + DI_UID) : get16(di + DI_UID16);
    ip->gid = fs->ffs.newfmt ? get32(di + DI_GID) : get16(di + DI_GID16);
    ip->size = get64(fs->desc.bo, di + DI_SIZE);
    if (ip->size > ffs_max_file(&fs->desc))
        return -EIO;   /* no block map reaches that far: damage */
    ip->atime = get32(di + DI_ATIME);
    ip->mtime = get32(di + DI_MTIME);
    ip->ctime = get32(di + DI_CTIME);
    uint32_t t = ip->mode & fs->desc.ifmt;
    if (t == fs->desc.ifchr || t == fs->desc.ifblk)
        ip->addr[0] = get32(di + DI_DB);
    else if (!ffs_short_link(fs, di))
        for (int i = 0; i < fs->desc.niaddr; i++)
            ip->addr[i] = get32(di + DI_DB + 4 * i);
    return 0;
}

static void put64(const byte_order_ops_t *bo, uint8_t *p, uint64_t v) {
    bo->put32(p, bo == &bo_be ? (uint32_t)(v >> 32) : (uint32_t)v);
    bo->put32(p + 4, bo == &bo_be ? (uint32_t)v : (uint32_t)(v >> 32));
}

static void put_time(const byte_order_ops_t *bo, uint8_t *di, int at, int nsat,
                     uint32_t t) {
    if (bo->get32(di + at) != t) {
        bo->put32(di + at, t);
        bo->put32(di + nsat, 0);
    }
}

/* di_blocks: the sectors the inode's blocks take, the tail being only as long
 * as the size needs. */
int ffs_sectors(filsys_edition_t *fs, const filsys_inode_t *ip, uint32_t *out) {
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
    *out = (uint32_t)(frags * (fs->ffs.fsize / FFS_SECTOR));
    return 0;
}

static int ffs_write_inode(filsys_edition_t *fs, uint32_t ino, const filsys_inode_t *ip) {
    if (fs->readonly)
        return -EROFS;
    const byte_order_ops_t *bo = fs->desc.bo;
    if (!fs->ffs.newfmt && (ip->uid > 0xffff || ip->gid > 0xffff))
        return -EINVAL;
    uint8_t di[FFS_DINODE];
    int rc = ffs_dinode(fs, ino, di);
    if (rc)
        return rc;
    int wasdir = (bo->get16(di + DI_MODE) & fs->desc.ifmt) == fs->desc.ifdir;
    int isdir = (ip->mode & fs->desc.ifmt) == fs->desc.ifdir;

    if (ip->mode == 0) {   /* freed: nothing left but the generation */
        uint32_t gen = bo->get32(di + DI_GEN);
        memset(di, 0, sizeof di);
        bo->put32(di + DI_GEN, gen);
    } else {
        uint32_t sectors = 0;
        rc = ffs_sectors(fs, ip, &sectors);
        if (rc)
            return rc;
        bo->put16(di + DI_MODE, (uint16_t)ip->mode);
        bo->put16(di + DI_NLINK, (uint16_t)ip->nlink);
        if (fs->ffs.newfmt) {
            bo->put32(di + DI_UID, ip->uid);
            bo->put32(di + DI_GID, ip->gid);
        } else {
            bo->put16(di + DI_UID16, (uint16_t)ip->uid);
            bo->put16(di + DI_GID16, (uint16_t)ip->gid);
        }
        put64(bo, di + DI_SIZE, ip->size);
        put_time(bo, di, DI_ATIME, DI_ATIMENS, ip->atime);
        put_time(bo, di, DI_MTIME, DI_MTIMENS, ip->mtime);
        put_time(bo, di, DI_CTIME, DI_CTIMENS, ip->ctime);
        bo->put32(di + DI_BLOCKS, sectors);
        uint32_t t = ip->mode & fs->desc.ifmt;
        if (t == fs->desc.ifchr || t == fs->desc.ifblk) {
            bo->put32(di + DI_DB, (uint32_t)ip->addr[0]);
        } else {
            /* a short symlink has no addresses: its bytes stay where they are */
            int inl = t == fs->desc.iflnk && ip->size < fs->ffs.maxsymlinklen &&
                      !sectors;
            if (!inl)
                for (int i = 0; i < fs->desc.niaddr; i++)
                    bo->put32(di + DI_DB + 4 * i, (uint32_t)ip->addr[i]);
        }
    }
    rc = ffs_dinode_put(fs, ino, di);
    if (!rc && wasdir != isdir)
        rc = ffs_count_dir(fs, ino, isdir ? 1 : -1);
    return rc;
}

static int ffs_inline_write(filsys_edition_t *fs, filsys_inode_t *ip,
                            const char *target, size_t len, int *done) {
    if (len >= fs->ffs.maxsymlinklen)
        return 0;
    uint8_t di[FFS_DINODE];
    int rc = ffs_dinode(fs, ip->ino, di);
    if (!rc) {
        memset(di + DI_DB, 0, FILSYS_NADDR * 4);
        memcpy(di + DI_DB, target, len);
        rc = ffs_dinode_put(fs, ip->ino, di);
    }
    if (!rc) {
        ip->size = len;
        rc = ffs_write_inode(fs, ip->ino, ip);
    }
    *done = rc;
    return 1;
}

static int ffs_inline_read(filsys_edition_t *fs, const filsys_inode_t *ip,
                           uint8_t *buf, size_t size, off_t off, ssize_t *done) {
    if ((ip->mode & fs->desc.ifmt) != fs->desc.iflnk ||
        ip->size >= fs->ffs.maxsymlinklen)
        return 0;
    uint8_t di[FFS_DINODE];
    int rc = ffs_dinode(fs, ip->ino, di);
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
        memcpy(buf, di + DI_DB + off, n);
        *done = (ssize_t)n;
    }
    return 1;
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
    return t == fs->desc.ifreg || t == fs->desc.iflnk ? FILSYS_IN_IREG
                                                     : FILSYS_IN_UNKNOWN;
}

/* di_blocks counts 512-byte sectors (the descriptor's stat_unit). */
static int ffs_allocated(filsys_edition_t *fs, const filsys_inode_t *ip, uint64_t *out) {
    uint8_t di[FFS_DINODE];
    int rc = ffs_dinode(fs, ip->ino, di);
    if (rc)
        return rc;
    *out = fs->desc.bo->get32(di + DI_BLOCKS);
    return 0;
}

/* The totals into the superblock, in the old fields and, where they are kept,
 * the later ones. */
static void ffs_sb_totals(filsys_edition_t *fs) {
    const byte_order_ops_t *bo = fs->desc.bo;
    const ffs_state *f = &fs->ffs;
    const uint64_t v[4] = { f->ndir, f->nbfree, f->nifree, f->nffree };
    uint32_t now = (uint32_t)filsys_now();
    for (int i = 0; i < 4; i++)
        bo->put32(f->sb + SB_NDIR + 4 * i, (uint32_t)v[i]);
    bo->put32(f->sb + SB_TIME, now);
    if (f->sb[SB_OLDFLAGS] & OLDFLAGS_UPDATED) {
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
    if (ffs_put(fs, f->sb, FFS_SBREAD, f->sbloc))
        return -EIO;
    f->dirty = 0;
    return 0;
}

static int ffs_set_clean(filsys_edition_t *fs, int clean) {
    if (fs->readonly || !fs->ffs.sb)
        return 0;
    fs->ffs.sb[SB_CLEAN] = (uint8_t)clean;
    fs->ffs.sb[SB_FMOD] = 0;
    if (clean && (fs->ffs.sb[SB_OLDFLAGS] & OLDFLAGS_UPDATED))
        fs->desc.bo->put32(fs->ffs.sb + SB_FLAGS,
                           fs->desc.bo->get32(fs->ffs.sb + SB_FLAGS) &
                               ~(uint32_t)FLAGS_NEEDSFSCK);
    fs->fmod = !clean;
    fs->ffs.dirty = 1;
    return ffs_flush(fs);
}

/* Marking it in use, which a mount does once it holds the lock: here an
 * unclean volume is refused, so that a second writer of one already mounted
 * hears of the lock instead. */
static int ffs_mark_dirty(filsys_edition_t *fs) {
    if (fs->fmod && !fs->desc.repair) {
        printf("ufs: not writable: it was not unmounted cleanly: check it with "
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
    if (fs->desc.bo->get32(sb + SB_POSTBLFORMAT) != 1)
        return "the 4.2BSD form of cylinder group is not supported yet";
    if (!f->cgsize || f->cgsize > fs->desc.bsize || f->cgsize % f->fsize ||
        f->cssize % f->fsize || f->cssize < (uint64_t)f->ncg * 16 ||
        f->cssize > (uint64_t)f->ncg * 16 + 65536 ||
        (uint64_t)f->csaddr + f->cssize / f->fsize > fs->fsize ||
        f->dblkno < f->iblkno || f->dblkno >= f->fpg)
        return "its cylinder group sizes do not add up";
    return NULL;
}

/* Why this volume may not be written, or NULL. */
static const char *ffs_unwritable(const filsys_edition_t *fs, const uint8_t *sb) {
    uint32_t (*get32)(const uint8_t *) = fs->desc.bo->get32;
    const char *why = ffs_no_maps(fs, sb);
    if (why)
        return why;
    uint32_t harmless = FLAGS_HARMLESS;
    if (fs->desc.repair)
        harmless |= FLAGS_NEEDSFSCK;
    if ((sb[SB_OLDFLAGS] & OLDFLAGS_UPDATED) && (get32(sb + SB_FLAGS) & ~harmless))
        return "it uses a journal, check hashes or another feature that writing "
               "would break";
    if (sb[SB_OLDFLAGS] & OLDFLAGS_UPDATED)
        for (int i = 0; i < SB_NSNAP; i++)
            if (get32(sb + SB_SNAPINUM + 4 * i))
                return "it has snapshots, which writing would break";
    return NULL;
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
        printf("ufs: not %s: %s\n", fs->readonly ? "checkable" : "writable", why);
        return -EROFS;
    }
    f->sb = filsys_alloc(FILSYS_AL_MOUNT, FFS_SBREAD, 0);
    f->cs = filsys_alloc(FILSYS_AL_MOUNT, f->cssize, 0);
    if (!f->sb || !f->cs)
        return -ENOMEM;
    memcpy(f->sb, sb, FFS_SBREAD);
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

/* Take on the superblock `sb`: the sizes, and what writing and checking keep.
 * The byte order is the descriptor's. */
int ffs_bind(filsys_edition_t *fs, const uint8_t *sb) {
    uint32_t bsize = 0;
    filsys_bno_t size = 0;
    const char *why = NULL;
    if (ffs_decode(sb, fs->desc.bo, &fs->ffs, &bsize, &size, &why))
        return -EINVAL;
    fs->desc.bsize = bsize;
    fs->desc.nindir = bsize / 4;
    fs->fsize = size;
    fs->maxino = fs->ffs.ncg * fs->ffs.ipg - 1;
    fs->time = fs->ffs.time;
    fs->fmod = sb[SB_CLEAN] != 1;
    return ffs_load(fs, sb);
}

/* Write the root inode of a volume being made, before its groups exist to
 * count it in. */
int ffs_put_root(filsys_edition_t *fs, const filsys_inode_t *ip) {
    const byte_order_ops_t *bo = fs->desc.bo;
    uint8_t di[FFS_DINODE];
    int rc = ffs_dinode(fs, ip->ino, di);
    if (rc)
        return rc;
    bo->put16(di + DI_MODE, (uint16_t)ip->mode);
    bo->put16(di + DI_NLINK, (uint16_t)ip->nlink);
    put64(bo, di + DI_SIZE, ip->size);
    put_time(bo, di, DI_ATIME, DI_ATIMENS, ip->atime);
    put_time(bo, di, DI_MTIME, DI_MTIMENS, ip->mtime);
    put_time(bo, di, DI_CTIME, DI_CTIMENS, ip->ctime);
    bo->put32(di + DI_DB, (uint32_t)ip->addr[0]);
    bo->put32(di + DI_BLOCKS, fs->ffs.fsize / FFS_SECTOR);
    return ffs_dinode_put(fs, ip->ino, di);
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
    int rc = ffs_bytes(fs, sb, FFS_SBREAD, FFS_SBOFF);
    uint32_t bsize = 0;
    filsys_bno_t size = 0;
    const char *why = NULL;
    if (!rc && ffs_decode(sb, fs->desc.bo, &fs->ffs, &bsize, &size, &why))
        rc = -EINVAL;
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

    rc = ffs_bind(fs, sb);
    filsys_free(FILSYS_AL_SCRATCH, sb, FFS_SBREAD);
    return rc ? ffs_fail(fs, rc) : 0;
}

static int ffs_close(filsys_edition_t *fs) {
    int rc = ffs_flush(fs);
    ffs_forget(fs);
    if (fs->fd >= 0 || fs->io_state)
        filsys_host_detach(fs);
    filsys_io_release(fs);
    return rc;
}

static int ffs_probe(filsys_edition_t *fmt, const filsys_io_t *io, uint64_t base,
                     int bsize, uint64_t nbytes, filsys_probe_t *res) {
    (void)bsize;
    if (base + FFS_SBOFF + FFS_SBREAD > nbytes)
        return 0;
    uint8_t *sb = filsys_alloc(FILSYS_AL_SCRATCH, FFS_SBREAD, 0);
    if (!sb)
        return 0;
    int found = 0;
    ffs_state f;
    uint32_t bs = 0;
    filsys_bno_t size = 0;
    const char *why = NULL;
    if (io->read(fmt, sb, FFS_SBREAD, (off_t)(base + FFS_SBOFF)) == 0) {
        const byte_order_ops_t *bo =
            bo_le.get32(sb + SB_MAGIC) == FFS_UFS1_MAGIC ? &bo_le :
            bo_be.get32(sb + SB_MAGIC) == FFS_UFS1_MAGIC ? &bo_be : NULL;
        if (bo) {
            res->class = "UFS1";
            res->byteorder = bo == &bo_le ? "le" : "be";
            res->bitmap = 1;
            res->conf = FILSYS_PROBE_MAGIC;
            if (ffs_decode(sb, bo, &f, &bs, &size, &why)) {
                res->why = why;
                found = 2;
            } else if (base + size * f.fsize > nbytes) {
                res->why = "the volume is longer than the image";
                found = 2;
            } else {
                /* findfs reckons the end as fsize * blocksize */
                res->blocksize = f.fsize;
                res->fsize = size;
                res->note = f.newfmt ? "4.4BSD form" : "4.2BSD form";
                found = 1;
            }
        }
    }
    filsys_free(FILSYS_AL_SCRATCH, sb, FFS_SBREAD);
    return found;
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
};

const struct filsys_ops ffs_ops = {
    .name        = "ufs",
    .transport   = 1,
    .dir         = &dir_ffs,
    .inode       = &inode_ffs,
    .blocksize   = ffs_blocksize,
    .probe       = ffs_probe,
    .open        = ffs_open,
    .close       = ffs_close,
    .sync        = ffs_flush,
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
    .statfs      = ffs_statfs,
    .max_file    = ffs_max_file,
};
