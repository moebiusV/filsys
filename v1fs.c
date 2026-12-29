/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* v1fs.c - First Edition (V1) Unix filesystem, on-disk access layer.
 *
 * Reads and writes a V1 filesystem image.  The allocator is a pair of bitmaps
 * in the superblock (a free-block map where 1 = free, and an inode map where
 * 0 = free, indexed from inode 41); there is no s_isize -- the i-list size is
 * derived from the inode-map size.  Directory entries are 10 bytes.  See
 * v1fs.h.
 */
#include "v1fs.h"
#include "filsys_ops.h"
#include "instrument.h"

#include "filsys_sys.h"

/* V1 counts in sixtieths of a second, so its 32 bits end sooner. */
static uint32_t sixtieths(int64_t t) {
    return t < 0 ? 0 : t > 0xffffffffll / 60 ? 0xffffffffu : (uint32_t)t * 60u;
}

static int super_write(v1fs_t *fs);

/* ---- lifecycle --------------------------------------------------------- */

int v1fs_open(v1fs_t *fs, const char *path, int readonly,
              const filsys_desc_t *proto, uint64_t offset) {
    if (&fs->desc != proto)
        fs->desc = *proto;   /* copy the static descriptor fields */
    fs->readonly = readonly;
    /* A bound transport (a label's slice, a kernel's mount) speaks its own
     * offsets and has its size; a file is opened here. */
    int bound = fs->io_state != NULL;
    fs->base = bound ? 0 : offset;
    int rc = 0;
    if (!bound && (rc = filsys_host_attach(fs, path, readonly)))
        return rc;

    /* two blocks: from the allocator, a kernel's stack being small */
    uint8_t *sb = filsys_alloc(FILSYS_AL_SCRATCH, V1_BSIZE * 2, 0);
    if (!sb) {
        filsys_host_detach(fs);
        filsys_io_release(fs);
        return -ENOMEM;
    }
    if (v1fs_read_block(fs, 0, sb) || v1fs_read_block(fs, 1, sb + V1_BSIZE)) {
        rc = -EIO;
        goto fail;
    }

    fs->bm.freemap_bytes = bo_get16le(sb + 0);
    uint32_t freemap_off = 2;
    uint32_t inodemap_bytes_off = freemap_off + fs->bm.freemap_bytes;
    fs->bm.inodemap_bytes = bo_get16le(sb + inodemap_bytes_off);
    uint32_t inodemap_off = inodemap_bytes_off + 2;

    /* Reject a superblock whose maps spill past blocks 0+1, or a zero map. */
    if (fs->bm.freemap_bytes == 0 ||
        inodemap_off + fs->bm.inodemap_bytes > V1_BSIZE * 2) {
        rc = -EINVAL;
        goto fail;
    }

    fs->fsize = (uint32_t)fs->bm.freemap_bytes * 8;
    fs->maxino = (uint32_t)fs->bm.inodemap_bytes * 8;

    /* Reject a filesystem that claims more disk than the image holds, or one
     * with no data area (i-list must leave at least one data block). */
    uint64_t imgsize = fs->imgsize;
    if ((!bound && filsys_dev_size(fs->fd, &imgsize) != 0) ||
        fs->base + (uint64_t)fs->fsize * V1_BSIZE > imgsize ||
        fs->fsize <= v1_data_start(fs->maxino)) {
        rc = -EINVAL;
        goto fail;
    }
    fs->imgsize = imgsize;

    fs->bm.freemap = filsys_alloc(FILSYS_AL_MOUNT, fs->bm.freemap_bytes, 0);
    fs->bm.inodemap = filsys_alloc(FILSYS_AL_MOUNT, fs->bm.inodemap_bytes, 0);
    if (!fs->bm.freemap || !fs->bm.inodemap) {
        filsys_free(FILSYS_AL_MOUNT, fs->bm.freemap, fs->bm.freemap_bytes);
        filsys_free(FILSYS_AL_MOUNT, fs->bm.inodemap, fs->bm.inodemap_bytes);
        rc = -ENOMEM;
        goto fail;
    }
    memcpy(fs->bm.freemap, sb + freemap_off, fs->bm.freemap_bytes);
    memcpy(fs->bm.inodemap, sb + inodemap_off, fs->bm.inodemap_bytes);
    filsys_free(FILSYS_AL_SCRATCH, sb, V1_BSIZE * 2);

    /* Seed the free-space totals for statfs. */
    for (filsys_bno_t b = v1_data_start(fs->maxino); b < fs->fsize; b++)
        if (fs->bm.freemap[b >> 3] & (1u << (b & 7)))
            fs->bm.tfree++;
    for (uint32_t i = V1_ROOTINO; i <= fs->maxino; i++) {
        uint32_t bit = i - V1_ROOTINO;
        if (!(fs->bm.inodemap[bit >> 3] & (1u << (bit & 7))))
            fs->bm.tinode++;
    }
    return 0;
fail:
    filsys_free(FILSYS_AL_SCRATCH, sb, V1_BSIZE * 2);
    filsys_host_detach(fs);
    filsys_io_release(fs);
    return rc;
}

int v1fs_close(v1fs_t *fs) {
    int rc = 0;
    if (fs->fd >= 0 || fs->io_state) {   /* a file, or a bound transport */
        if (!fs->readonly)
            rc = super_write(fs);
        filsys_host_detach(fs);
    }
    filsys_io_release(fs);
    filsys_free(FILSYS_AL_MOUNT, fs->bm.freemap, fs->bm.freemap_bytes);
    filsys_free(FILSYS_AL_MOUNT, fs->bm.inodemap, fs->bm.inodemap_bytes);
    fs->bm.freemap = NULL;
    fs->bm.inodemap = NULL;
    return rc;
}

int v1fs_sync(v1fs_t *fs) {
    if (fs->readonly)
        return 0;
    return super_write(fs);
}

/* ---- block io ---------------------------------------------------------- */

int v1fs_read_block(v1fs_t *fs, filsys_bno_t bno, uint8_t *buf) {
    uint64_t off = fs->base + (uint64_t)bno * V1_BSIZE;
    if (filsys_check_range(fs, off, V1_BSIZE))
        return -EINVAL;
    return fs->io->read(fs, buf, V1_BSIZE, (off_t)off);
}

int v1fs_write_block(v1fs_t *fs, filsys_bno_t bno, const uint8_t *buf) {
    if (fs->readonly)
        return -EROFS;
    uint64_t off = fs->base + (uint64_t)bno * V1_BSIZE;
    if (filsys_check_range(fs, off, V1_BSIZE))
        return -EINVAL;
    return fs->io->write(fs, buf, V1_BSIZE, (off_t)off);
}

/* ---- superblock persistence --------------------------------------------- */

static int super_write(v1fs_t *fs) {
    if (fs->readonly)
        return 0;
    uint8_t *sb = filsys_alloc(FILSYS_AL_SCRATCH, V1_BSIZE * 2, 0);
    if (!sb)
        return -ENOMEM;
    int rc = -EIO;
    if (v1fs_read_block(fs, 0, sb) || v1fs_read_block(fs, 1, sb + V1_BSIZE))
        goto done;
    uint32_t freemap_off = 2;
    uint32_t inodemap_off = freemap_off + fs->bm.freemap_bytes + 2;
    memcpy(sb + freemap_off, fs->bm.freemap, fs->bm.freemap_bytes);
    memcpy(sb + inodemap_off, fs->bm.inodemap, fs->bm.inodemap_bytes);
    if (v1fs_write_block(fs, 0, sb) || v1fs_write_block(fs, 1, sb + V1_BSIZE))
        goto done;
    fs->fl_dirty = 0;
    rc = 0;
done:
    filsys_free(FILSYS_AL_SCRATCH, sb, V1_BSIZE * 2);
    return rc;
}

/* ---- inode io ---------------------------------------------------------- */

static int v1fs_read_inode_with(v1fs_t *fs, uint32_t ino, v1_inode_t *ip,
        uint8_t *raw) {
    if (ino == 0 || ino > fs->maxino)
        return -EINVAL;
    filsys_bno_t bno = v1_itod(ino);
    uint32_t off = v1_itoo(ino);
    if (v1fs_read_block(fs, bno, raw))
        return -EIO;
    const uint8_t *d = raw + off * V1_INODESZ;
    memset(ip, 0, sizeof(*ip));
    ip->ino   = ino;
    ip->mode  = bo_get16le(d + 0);
    ip->nlink = d[2];                 /* char */
    ip->uid   = d[3];                 /* char */
    ip->gid   = 0;                    /* V1 has no gid */
    ip->size  = bo_get16le(d + 4);
    for (int i = 0; i < V1_NIADDR; i++)
        ip->addr[i] = bo_get16le(d + 6 + 2 * i);
    /* V1 stores times as a 60 Hz clock tick count (60ths of a second), not
     * whole seconds like V6/V7; convert to seconds for the POSIX-facing layer.
     * The 32-bit counter wraps every ~2.27 years -- an inherent V1 quirk. */
    ip->ctime = bo_get32me(d + 22) / 60;
    ip->mtime = bo_get32me(d + 26) / 60;
    ip->atime = ip->mtime;            /* V1 has no atime */
    return 0;
}

int v1fs_read_inode(v1fs_t *fs, uint32_t ino, v1_inode_t *ip) {
    struct {
        uint8_t raw[V1_BSIZE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = v1fs_read_inode_with(fs, ino, ip, b->raw);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int v1fs_write_inode_with(v1fs_t *fs, uint32_t ino, const v1_inode_t *ip,
        uint8_t *raw) {
    if (ino == 0 || ino > fs->maxino)
        return -EINVAL;
    /* Allocator state before reference: flush the bitmap before this inode's
     * reference to a newly-allocated block/inode, so a crash can't leave it both
     * free and referenced. */
    if (fs->fl_dirty) {
        int rc = super_write(fs);
        if (rc)
            return rc;
    }
    filsys_bno_t bno = v1_itod(ino);
    uint32_t off = v1_itoo(ino);
    if (v1fs_read_block(fs, bno, raw))
        return -EIO;
    uint8_t *d = raw + off * V1_INODESZ;
    bo_put16le(d + 0, (uint16_t)ip->mode);
    d[2] = (uint8_t)ip->nlink;
    d[3] = (uint8_t)ip->uid;
    bo_put16le(d + 4, (uint16_t)ip->size);
    for (int i = 0; i < V1_NIADDR; i++)
        bo_put16le(d + 6 + 2 * i, (uint16_t)ip->addr[i]);
    bo_put32me(d + 22, sixtieths(ip->ctime));
    bo_put32me(d + 26, sixtieths(ip->mtime));
    return v1fs_write_block(fs, bno, raw);
}

int v1fs_write_inode(v1fs_t *fs, uint32_t ino, const v1_inode_t *ip) {
    struct {
        uint8_t raw[V1_BSIZE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = v1fs_write_inode_with(fs, ino, ip, b->raw);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* ---- allocation (bitmap) ------------------------------------------------ */

static int v1fs_balloc_with(v1fs_t *fs, filsys_bno_t *bno,
        uint8_t *z) {
    for (filsys_bno_t b = v1_data_start(fs->maxino); b < fs->fsize; b++) {
        if (fs->bm.freemap[b >> 3] & (1u << (b & 7))) {          /* 1 = free */
            fs->bm.freemap[b >> 3] &= (uint8_t)~(1u << (b & 7)); /* mark used */
            if (fs->bm.tfree) fs->bm.tfree--;
            *bno = b;
            /* Zero the freshly-allocated block so a deleted file's data
             * doesn't leak into a new one (V7's alloc() clrbuf()s). */
            memset(z, 0, V1_BSIZE * sizeof *z);
            if (v1fs_write_block(fs, b, z))
                return -EIO;
            fs->fl_dirty = 1;   /* free map changed: flush before reference */
            filsys_instr_balloc(b);
            return 0;
        }
    }
    return -ENOSPC;
}

int v1fs_balloc(v1fs_t *fs, filsys_bno_t *bno) {
    struct {
        uint8_t z[V1_BSIZE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = v1fs_balloc_with(fs, bno, b->z);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

int v1fs_bfree(v1fs_t *fs, filsys_bno_t bno) {
    if (bno < v1_data_start(fs->maxino) || bno >= fs->fsize)
        return 0;
    fs->bm.freemap[bno >> 3] |= (uint8_t)(1u << (bno & 7));
    fs->bm.tfree++;
    filsys_instr_bfree(bno);
    return 0;
}

int v1fs_ialloc(v1fs_t *fs, uint32_t *ino) {
    for (uint32_t i = V1_ROOTINO; i <= fs->maxino; i++) {
        uint32_t bit = i - V1_ROOTINO;                        /* first bit = inode 41 */
        if (!(fs->bm.inodemap[bit >> 3] & (1u << (bit & 7)))) {  /* 0 = free */
            fs->bm.inodemap[bit >> 3] |= (uint8_t)(1u << (bit & 7));
            if (fs->bm.tinode) fs->bm.tinode--;
            fs->fl_dirty = 1;   /* inode map changed: flush before reference */
            filsys_instr_ialloc(i);
            *ino = i;
            return 0;
        }
    }
    return -ENOSPC;
}

void v1fs_ifree(v1fs_t *fs, uint32_t ino) {
    if (ino < V1_ROOTINO || ino > fs->maxino)
        return;
    uint32_t bit = ino - V1_ROOTINO;
    fs->bm.inodemap[bit >> 3] &= (uint8_t)~(1u << (bit & 7));
    fs->bm.tinode++;
    filsys_instr_ifree(ino);
}

/* Rebuild the free-block map from the usage bitmap (icheck -s).  Only the
 * data area can be free; the superblock, i-list and device slots stay used. */
static filsys_bno_t v1fs_makefree(filsys_edition_t *fs, filsys_chkctx_t *cx)
{
    v1fs_t *f = fs;
    filsys_bno_t dstart = v1_data_start(f->maxino);
    uint32_t nfree = 0;
    memset(f->bm.freemap, 0, f->bm.freemap_bytes);
    for (filsys_bno_t b = dstart; b < f->fsize; b++) {
        filsys_bno_t off = b - dstart;
        if (!(cx->bmap[off >> 3] & (uint8_t)(1u << (off & 7)))) {
            f->bm.freemap[b >> 3] |= (uint8_t)(1u << (b & 7));
            nfree++;
        }
    }
    f->bm.tfree = nfree;
    super_write(f);
    return nfree;
}

/* Classify an inode into a checker state.  V1 has only an IFDIR type bit; a
 * device is a reserved i-number (below V1_ROOTINO), not a mode bit, and every
 * other allocated inode is a regular file -- so there is no unknown type. */
static uint8_t v1_inode_state(filsys_edition_t *fs, uint32_t ino, uint32_t mode) {
    (void)fs;
    if (mode == 0)
        return FILSYS_IN_UNALLOC;
    if (ino < V1_ROOTINO)
        return FILSYS_IN_ICHR;   /* reserved device inode */
    if (mode & V1_IFDIR)
        return FILSYS_IN_IDIR;
    return FILSYS_IN_IREG;
}

static uint32_t v1_chk_maxino(filsys_edition_t *fs)     { return ((v1fs_t *)fs)->maxino; }
static filsys_bno_t v1_chk_data_start(filsys_edition_t *fs) { v1fs_t *f = fs; return v1_data_start(f->maxino); }
static filsys_bno_t v1_chk_data_end(filsys_edition_t *fs)   { return ((v1fs_t *)fs)->fsize; }
/* V1's allocator is a bitmap: a block is free iff its freemap bit is set. */
static void v1_chk_walk_free(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_check_t *rep)
{
    v1fs_t *f = fs;
    filsys_bno_t dstart = v1_data_start(f->maxino);
    for (filsys_bno_t b = dstart; b < f->fsize; b++) {
        int fre = f->bm.freemap[b >> 3] & (uint8_t)(1u << (b & 7));
        if (!fre)
            continue;
        rep->free_blocks++;
        filsys_bno_t off = b - dstart;
        uint8_t m = (uint8_t)(1u << (off & 7));
        if (cx->bmap[off >> 3] & m) {
            printf("block %llu used and free\n", b);
            cx->dup_blocks++;
            rep->errors++;
        } else {
            cx->bmap[off >> 3] |= m;
        }
    }
}

int v1fs_check(v1fs_t *fs, v1_check_t *rep, int mode) {
    filsys_desc_t fmt = filsys_getformat(FILSYS_V1);
    return filsys_check_common(&fmt, fs, rep, mode);
}

/* ---- ops table ----------------------------------------------------------
 * Each op takes `void *` (the backend state).  The adapters forward to the
 * typed backend function; the `void *` argument converts implicitly to
 * v1fs_t*, so there is no cast anywhere. */


static uint32_t v1fs_blocksize_op(const filsys_desc_t *fs) { (void)fs; return V1_BSIZE; }


















static void v1fs_statfs_op(filsys_edition_t *fs, filsys_statfs_t *st) {
    v1fs_t *v1 = fs;
    st->blocks = v1->fsize;
    st->bfree = st->bavail = v1->bm.tfree;
    st->files = v1->maxino;
    st->ffree = v1->bm.tinode;
}
static const struct filsys_inode_ops inode_v1 = {
    .read_inode  = v1fs_read_inode,
    .write_inode = v1fs_write_inode,
    .bmap        = filsys_bmap,
    .inode_state = v1_inode_state,
    .allocated_blocks = filsys_allocated_blocks,
};

/* V1 superblock probe (blocks 0+1, dual bitmaps): no boot block, so the
 * filesystem starts AT `base`; the root inode 41 sits in block 4.  Returns 1
 * (validated) or 0 (not a candidate). */
static int v1_probe_with(filsys_edition_t *fmt, const filsys_io_t *io,
                    uint64_t base, int bsize, uint64_t nbytes, filsys_probe_t *res,
        uint8_t *blk) {
    (void)bsize;
    /* the maps' two lengths are all that is wanted of blocks 0 and 1 */
    uint8_t len[2];
    if (io->read(fmt, len, sizeof len, (off_t)base) != 0)
        return 0;
    uint16_t freemap_bytes = fmt->desc.bo->get16(len);
    if (freemap_bytes == 0)
        return 0;
    uint32_t inodemap_bytes_off = 2 + freemap_bytes;
    if (inodemap_bytes_off + 2 > V1_BSIZE * 2)
        return 0;
    if (io->read(fmt, len, sizeof len, (off_t)(base + inodemap_bytes_off)) != 0)
        return 0;
    uint16_t inodemap_bytes = fmt->desc.bo->get16(len);
    uint32_t inodemap_off = inodemap_bytes_off + 2;
    if (inodemap_bytes == 0 || inodemap_off + inodemap_bytes > V1_BSIZE * 2)
        return 0;
    uint32_t fsz = (uint32_t)freemap_bytes * 8;
    uint32_t maxino = (uint32_t)inodemap_bytes * 8;
    uint32_t dstart = (maxino + 31) / 16 + 1;
    if (fsz <= dstart || base + (uint64_t)fsz * V1_BSIZE > nbytes)
        return 0;
    if (io->read(fmt, blk, V1_BSIZE, (off_t)(base + 4 * V1_BSIZE)) != 0)
        return 0;
    const uint8_t *d = blk + 8 * 32;
    uint16_t mode = fmt->desc.bo->get16(d + 0);
    if ((mode & (0100000 | 0040000)) != (0100000 | 0040000)) {
        res->why = "root inode is not a directory";
        return 0;
    }
    uint16_t a0 = fmt->desc.bo->get16(d + 6);
    if (a0 < dstart || a0 >= fsz) {
        res->why = "root directory block out of range";
        return 0;
    }
    res->class = "v1, v2 or v3";
    res->isize = (uint16_t)dstart;
    res->fsize = fsz;
    res->blocksize = V1_BSIZE;
    res->bitmap = 1;
    res->conf = FILSYS_PROBE_STRUCTURAL;
    return 1;
}

static int v1_probe(filsys_edition_t *fmt, const filsys_io_t *io,
                    uint64_t base, int bsize, uint64_t nbytes, filsys_probe_t *res) {
    struct {
        uint8_t blk[V1_BSIZE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return 0;
    int rc = v1_probe_with(fmt, io, base, bsize, nbytes, res, b->blk);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

const struct filsys_ops v1fs_ops = {
    .name        = "v1",
    .dir         = &dir_fixed,
    .inode       = &inode_v1,
    .blocksize   = v1fs_blocksize_op,
    .probe       = v1_probe,
    .transport   = 1,
    .open        = v1fs_open,
    .close       = v1fs_close,
    .sync        = v1fs_sync,
    .read_block  = v1fs_read_block,
    .write_block = v1fs_write_block,
    .blk_get     = v1fs_read_block,
    .blk_put     = v1fs_write_block,
    .ialloc      = v1fs_ialloc,
    .ifree       = v1fs_ifree,
    .check       = filsys_check_op,
    .maxino      = v1_chk_maxino,
    .data_start  = v1_chk_data_start,
    .data_end    = v1_chk_data_end,
    .walk_free   = v1_chk_walk_free,
    .makefree    = v1fs_makefree,
    .is_clean    = filsys_is_clean,
    .statfs      = v1fs_statfs_op,
    .max_file    = filsys_max_file_op,
};

/* ---- allocator vtable: V1's dual bitmap -------------------------------- */

const alloc_ops_t bitmap_alloc_ops = {
    .balloc = v1fs_balloc,
    .bfree  = v1fs_bfree,
    .ialloc = v1fs_ialloc,
    .ifree  = v1fs_ifree,
    .sync   = v1fs_sync,
};
