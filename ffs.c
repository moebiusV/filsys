/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* ffs.c - the Berkeley Fast File System, UFS1: superblock, cylinder-group
 * arithmetic, inodes and block reads.  Read-only so far.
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
    FFS_DINODE = 128,
    FFS_SECTOR = 512,
};

/* Superblock field offsets. */
enum {
    SB_SBLKNO = 8, SB_IBLKNO = 16, SB_CGOFFSET = 24, SB_CGMASK = 28,
    SB_TIME = 32, SB_SIZE = 36, SB_DSIZE = 40, SB_NCG = 44, SB_BSIZE = 48,
    SB_FSIZE = 52, SB_FRAG = 56, SB_MINFREE = 60, SB_INOPB = 120,
    SB_IPG = 184, SB_FPG = 188, SB_NBFREE = 196, SB_NIFREE = 200,
    SB_NFFREE = 204, SB_MAXSYMLINKLEN = 1320, SB_INODEFMT = 1324,
    SB_MAGIC = FFS_MAGIC_OFF - FFS_SBOFF,
};

/* Inode field offsets. */
enum {
    DI_MODE = 0, DI_NLINK = 2, DI_UID16 = 4, DI_GID16 = 6, DI_SIZE = 8,
    DI_ATIME = 16, DI_MTIME = 24, DI_CTIME = 32, DI_DB = 40,
    DI_BLOCKS = 104, DI_UID = 112, DI_GID = 116,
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
    f->newfmt = get32(sb + SB_INODEFMT) == 2;
    if (f->newfmt)
        f->maxsymlinklen = get32(sb + SB_MAXSYMLINKLEN);

    if (!power_of_2(*bsize) || *bsize < 4096 || *bsize > 65536 ||
        !power_of_2(f->fsize) || f->fsize < FFS_SECTOR || f->fsize > *bsize ||
        f->frag != *bsize / f->fsize || f->frag > 8) {
        *why = "bad block or fragment size";
        return -1;
    }
    if (!f->ncg || !f->ipg || !f->fpg || f->inopb != *bsize / FFS_DINODE ||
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

static int ffs_write_block(filsys_edition_t *fs, filsys_bno_t bno, const uint8_t *buf) {
    (void)fs; (void)bno; (void)buf;
    return -EROFS;
}

/* The on-disk inode `ino` into di[FFS_DINODE]. */
static int ffs_dinode(filsys_edition_t *fs, uint32_t ino, uint8_t *di) {
    const ffs_state *f = &fs->ffs;
    if (ino == 0 || ino > fs->maxino)
        return -EINVAL;
    uint32_t cg = ino / f->ipg, in_cg = ino % f->ipg;
    filsys_bno_t frag = (filsys_bno_t)cg * f->fpg +
                        (filsys_bno_t)f->cgoffset * (cg & ~f->cgmask) +
                        f->iblkno + (in_cg / f->inopb) * f->frag;
    uint64_t off = frag * f->fsize + (ino % f->inopb) * (uint64_t)FFS_DINODE;
    if (frag >= fs->fsize)
        return -EIO;
    uint8_t sec[FFS_SECTOR];
    if (ffs_bytes(fs, sec, sizeof sec, off & ~(uint64_t)(FFS_SECTOR - 1)))
        return -EIO;
    memcpy(di, sec + (off & (FFS_SECTOR - 1)), FFS_DINODE);
    return 0;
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

static int ffs_write_inode(filsys_edition_t *fs, uint32_t ino, const filsys_inode_t *ip) {
    (void)fs; (void)ino; (void)ip;
    return -EROFS;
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

static int ffs_fail(filsys_edition_t *fs, int err) {
    filsys_host_detach(fs);
    filsys_io_release(fs);
    return err;
}

static int ffs_open(filsys_edition_t *fs, const char *path, int readonly,
                    const filsys_desc_t *proto, uint64_t offset) {
    int bound = fs->io_state != NULL;
    if (&fs->desc != proto)
        fs->desc = *proto;
    fs->readonly = readonly;
    fs->base = bound ? 0 : offset;
    if (!readonly)
        return ffs_fail(fs, -EROFS);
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
    filsys_free(FILSYS_AL_SCRATCH, sb, FFS_SBREAD);
    if (rc)
        return ffs_fail(fs, rc);

    /* The volume has to be all there. */
    uint64_t rawsize = 0;
    int sized = bound || filsys_dev_size(fs->fd, &rawsize) == 0;
    uint64_t end = fs->base + size * fs->ffs.fsize;
    if (!sized || (bound ? end > fs->imgsize : !filsys_fits_image(end, rawsize)))
        return ffs_fail(fs, -EINVAL);
    if (!bound)
        fs->imgsize = end > rawsize ? end : rawsize;

    fs->desc.bsize = bsize;
    fs->desc.nindir = bsize / 4;
    fs->fsize = size;
    fs->maxino = fs->ffs.ncg * fs->ffs.ipg - 1;
    fs->time = fs->ffs.time;
    return 0;
}

static int ffs_close(filsys_edition_t *fs) {
    if (fs->fd >= 0 || fs->io_state)
        filsys_host_detach(fs);
    filsys_io_release(fs);
    return 0;
}

static int ffs_sync(filsys_edition_t *fs) {
    (void)fs;
    return 0;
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
    (void)fs; (void)ino;
    return -EROFS;
}

static void ffs_ifree(filsys_edition_t *fs, uint32_t ino) {
    (void)fs; (void)ino;
}

static int ffs_balloc(filsys_edition_t *fs, filsys_bno_t *bno) {
    (void)fs; (void)bno;
    return -EROFS;
}

static int ffs_bfree(filsys_edition_t *fs, filsys_bno_t bno) {
    (void)fs; (void)bno;
    return -EROFS;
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

static const struct filsys_inode_ops inode_ffs = {
    .read_inode  = ffs_read_inode,
    .write_inode = ffs_write_inode,
    .bmap        = filsys_bmap,
    .inode_state = ffs_inode_state,
    .allocated_blocks = ffs_allocated,
    .inline_read = ffs_inline_read,
};

const alloc_ops_t ffs_alloc_ops = {
    .balloc = ffs_balloc,
    .bfree  = ffs_bfree,
    .ialloc = ffs_ialloc,
    .ifree  = ffs_ifree,
    .sync   = ffs_sync,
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
    .sync        = ffs_sync,
    .read_block  = ffs_read_block,
    .write_block = ffs_write_block,
    .blk_get     = ffs_read_block,
    .blk_put     = ffs_write_block,
    .ialloc      = ffs_ialloc,
    .ifree       = ffs_ifree,
    .check       = filsys_check_op,
    .is_clean    = filsys_is_clean,
    .statfs      = ffs_statfs,
    .max_file    = ffs_max_file,
};
