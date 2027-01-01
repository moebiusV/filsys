/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* v7fs.c - Seventh Edition Unix filesystem, on-disk access layer.
 *
 * Reads and writes a V7 filesystem image, and a 32V (VAX) image under the
 * same code with the little-endian byte order selected (see v7fs.h).  The
 * allocation algorithms (balloc/bfree/ialloc/ifree) mirror the V7 kernel's
 * sys/alloc.c so the free list stays interchangeable with what a running
 * kernel expects.
 */
#ifndef _KERNEL   /* libc's visibility; in a kernel it would hide the BSD types */
#define _POSIX_C_SOURCE 200809L
#endif

#include "v7fs.h"
#include "filsys_ops.h"
#include "instrument.h"

#include "filsys_sys.h"

/* Flush the allocator state: the free list rides v7fs_super_write; the bitmap forms
 * write their bitmap (in-superblock via v7fs_super_write, out-of-superblock via its
 * blocks) and then the superblock. */
static int flush_fs(filsys_edition_t *fs) {
    if (fs->desc.freemap != V8_FREEMAP_LIST)
        return v8_bitmap_sync(fs);
    return v7fs_super_write(fs);
}

/* ---- lifecycle --------------------------------------------------------- */

/* Close the image and release a bound slice.  Safe when none is bound. */
static int open_fail(filsys_edition_t *fs, int err) {
    filsys_host_detach(fs);
    filsys_io_release(fs);
    return err;
}

int v7fs_open(filsys_edition_t *fs, const char *path, int readonly,
              const filsys_desc_t *proto, uint64_t offset);

static int v7fs_open_buf_with(filsys_edition_t *fs, const char *path, int readonly,
              const filsys_desc_t *proto, uint64_t offset, uint8_t *sb,
        uint8_t *probe) {
    int bound = fs->io_state != NULL;
    if (&fs->desc != proto)
        fs->desc = *proto;   /* copy the static descriptor fields */
    fs->readonly = readonly;
    /* A bound slice (label.c) already speaks slice-relative offsets.  fs->base
     * is 0 in that view; where the slice is on the disk lives in the map. */
    fs->base = bound ? 0 : offset;
    if (!bound) {
        int rc = filsys_host_attach(fs, path, readonly);
        if (rc)
            return rc;
    }

    if (fs->desc.dyn_bsize) {
        /* System V: the 512-byte superblock sits at a fixed byte offset (512),
         * not "block 1" -- that only coincides with byte 512 when the block size
         * is 512.  s_type sits four bytes after the magic (508, or 500 on the
         * packed UNIX PC superblock). */
        int mag = fs->desc.magic_off;
        if (fs->io->read(fs, probe, 512, 512 + (off_t)fs->base))
            return open_fail(fs, -EIO);
        if (!fs->desc.ignore_magic &&
            fs->desc.bo->get32(probe + mag) != V7_SYSV_MAGIC)
            return open_fail(fs, -EINVAL);
        uint32_t t = fs->desc.bo->get32(probe + mag + 4);
        uint32_t bsize = t == V7_SYSV_Fs1b ? 512 : t == V7_SYSV_Fs2b ? 1024 : t == V7_SYSV_Fs4b ? 2048 : 0;
        if (bsize == 0)
            return open_fail(fs, -EINVAL);
        /* The logical block size and the indirect-block entry count both follow
         * from s_type; the 4-byte daddr_t is fixed. */
        fs->desc.bsize = bsize;
        fs->desc.nindir = bsize / fs->desc.daddr_wid;
    }

    if (fs->desc.dyn_bsize) {
        /* The System V superblock is a 512-byte struct at byte 512, whatever the
         * logical block size (for 1K/2K blocks it lives inside logical block 0). */
        if (fs->io->read(fs, sb, 512, 512 + (off_t)fs->base))
            return open_fail(fs, -EIO);
    } else if (v7fs_read_block(fs, v7_superb(fs), sb)) {
        return open_fail(fs, -EIO);
    }
    uint16_t (*get16)(const uint8_t *) = fs->desc.bo->get16;
    uint32_t (*get32)(const uint8_t *) = fs->desc.bo->get32;
    if (fs->desc.sb_decode) {
        /* V8-family: the rearranged superblock is decoded by the format's own
         * codec (v8_sb_decode), which also validates the cache counts. */
        if (fs->desc.sb_decode(fs, sb))
            return open_fail(fs, -EINVAL);
    } else if (fs->desc.isize_count) {
        /* V6: 16-bit superblock (s_fsize and the free cache are 2 bytes). */
        fs->isize  = get16(sb + 0);
        fs->fsize  = get16(sb + 2);
        fs->fl.nfree  = get16(sb + 4);
        for (int i = 0; i < fs->desc.nicfree; i++)
            fs->fl.free[i] = get16(sb + 6 + 2 * i);
        fs->fl.ninode = get16(sb + 206);
        for (int i = 0; i < fs->desc.nicinod; i++)
            fs->fl.inode[i] = get16(sb + 208 + 2 * i);
        fs->time   = get32(sb + 412);
        fs->fmod   = sb[410];              /* s_fmod */
    } else {
        fs->isize  = get16(sb + 0);
        fs->fsize  = get32(sb + sb_fsize_off(fs->desc.pack4));
        fs->fl.nfree  = get16(sb + sb_nfree_off(fs->desc.pack4));
        for (int i = 0; i < fs->desc.nicfree; i++)
            fs->fl.free[i] = get32(sb + sb_free_off(fs->desc.pack4) + 4 * i);
        fs->fl.ninode = get16(sb + sb_ninode_off(fs->desc.pack4, fs->desc.nicfree));
        for (int i = 0; i < V7_NICINOD; i++)
            fs->fl.inode[i] = get16(sb + sb_inode_off(fs->desc.pack4, fs->desc.nicfree) + 2 * i);
        fs->time   = get32(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree));
        fs->fmod   = sb[sb_time_off(fs->desc.pack4, fs->desc.nicfree) - fs->desc.fmod_back];  /* s_fmod */
    }
    if (fs->desc.sb_decode && fs->desc.freemap != V8_FREEMAP_LIST) {
        /* V8-family bitmap forms: load the free-space bitmap into core (from
         * the superblock for the in-superblock form, from its blocks for the
         * out-of-superblock v10 form). */
        if (v8_bitmap_load(fs, sb))
            return open_fail(fs, -EIO);
    }
    /* The free/inode cache counts are bounded by the cache depth.  A value past
     * it means this superblock was mis-decoded (the wrong edition, e.g. a V7
     * volume opened as V6) -- reject before the free-list walk reads cur[nfree]
     * out of bounds. */
    if (fs->fl.nfree > fs->desc.nicfree || fs->fl.ninode > fs->desc.nicinod)
        return open_fail(fs, -EINVAL);
    if (v7_icheck_edition(fs)) {
        fs->m = fs->desc.bo->get16(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree) + 10);
        fs->n = fs->desc.bo->get16(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree) + 12);
    }
    if (v7_spaced(&fs->desc) && !fs->desc.sb_decode) {
        int at = sb_time_off(fs->desc.pack4, fs->desc.nicfree) + (fs->desc.has_dinfo ? 4 : 10);
        fs->m = fs->desc.bo->get16(sb + at);
        fs->n = fs->desc.bo->get16(sb + at + 2);
    }
    if (sysv_dinfo_edition(fs)) {   /* s_dinfo[0..1], right after s_time */
        fs->m = fs->desc.bo->get16(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree) + 4);
        fs->n = fs->desc.bo->get16(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree) + 6);
    }
    if (fs->desc.interleave) {
        fs->m      = fs->desc.bo->get16(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree) + 10);
        fs->n      = fs->desc.bo->get16(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree) + 12);
        fs->unique = fs->desc.bo->get32(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree) + 26);
    }
    if (!fs->desc.ignore_magic && fs->desc.magic &&
        fs->desc.bo->get32(sb + fs->desc.magic_off) != fs->desc.magic) {
        /* Xenix carries a magic at superblock offset 1016; System V carries one
         * at 504.  Validate it rather than mis-decoding a foreign volume named
         * with this edition. */
        return open_fail(fs, -EINVAL);
    }
    /* Xenix's s_type (after the magic) may say 512-byte blocks.  SVR4's Xenix
     * code reads 1024-byte blocks only and no source filsys has lays out the
     * 512-byte kind, so it is refused rather than misread. */
    if (fs->desc.magic == V7_XEN_MAGIC && !fs->desc.ignore_magic &&
        fs->desc.bo->get32(sb + fs->desc.magic_off + 4) == 1)
        return open_fail(fs, -EOPNOTSUPP);

    /* Reject a superblock that claims more disk than the image file actually
     * holds, one with no data area, or an i-list too small to subtract 2 from
     * (`(isize - 2)` underflows when isize is 0 or 1, turning the inode walk
     * into a multi-gigabyte loop).  Without this, a corrupt image can make
     * the checker (and directory readers) allocate gigabytes.  In a bound
     * slice the limit is the slice's length, not the raw file: a corrupt
     * s_fsize that merely fits in the file must still be rejected. */
    uint64_t rawsize = 0;
    int sized = fs->io_state || filsys_dev_size(fs->fd, &rawsize) == 0;
    uint64_t limit = fs->io_state ? fs->imgsize : rawsize;
    uint64_t end = fs->base + (uint64_t)fs->fsize * fs->desc.bsize;
    if (!sized ||
        fs->isize < (fs->desc.isize_count ? 1 : v7_ilist(fs)) ||
        (fs->io_state ? end > limit : !filsys_fits_image(end, limit)) ||
        fs->fsize <= v7_data_first(fs))
        return open_fail(fs, -EINVAL);

    /* This comes after the geometry checks: counting walks the i-list, and an
     * isize of 0 or 1 makes that a walk of four billion inodes.
     *
     * s_tfree/s_tinode carry the true free-space totals (v7fs_makefree writes
     * them); the 50/100-entry caches are only the in-core spill.  Read them so
     * statfs can report real free space rather than the cache depth.  V6 has no
     * such fields, so its totals are recomputed from the free list + i-list.
     * The V8-family codec already read them. */
    if (!fs->desc.sb_decode && !fs->desc.isize_count) {
        int at = sb_tfree_off(fs->desc.pack4, fs->desc.nicfree, fs->desc.has_dinfo);
        fs->fl.disk_tfree = fs->desc.bo->get32(sb + at);
        fs->fl.disk_tinode = fs->desc.bo->get16(sb + at + 4);
        fs->fl.disk_time = fs->desc.bo->get32(sb + sb_time_off(fs->desc.pack4,
                                                              fs->desc.nicfree));
        fs->fl.has_totals = 1;
        /* s_fname[6] and s_fpack[6] follow s_tinode, after s_m and s_n where
         * no s_dinfo comes first.  A name set for another layout reads here as
         * NULs and then text, which no tool writes. */
        if (!fs->desc.magic && fs->desc.bsize == 512) {
            const uint8_t *name = sb + at + 6 + (fs->desc.has_dinfo ? 0 : 4);
            int text = 0;
            for (int i = 1; i < 12; i++)
                text |= name[i];
            fs->fl.broken_name = !name[0] && text;
        }
    }
    if (fs->desc.sb_decode)
        ;   /* totals already read by v8_sb_decode */
    else if (fs->desc.isize_count)
        v6_count_free(fs, &fs->fl.tfree, &fs->fl.tinode);
    else if ((!fs->desc.pack4 || fs->desc.magic) && !v7_icheck_edition(fs)) {
        int toff = sb_tfree_off(fs->desc.pack4, fs->desc.nicfree, fs->desc.has_dinfo);
        fs->fl.tfree  = fs->desc.bo->get32(sb + toff);
        fs->fl.tinode = fs->desc.bo->get16(sb + toff + 4);
    } else {
        /* V7, 32V and System III: the s_tfree/s_tinode words are there but no
         * kernel of theirs keeps them (only icheck -s and mkfs write them, OB-9),
         * so statfs would report a stale total; recompute them from the free list
         * and i-list -- exactly what the V6 branch above does for its layout. */
        v7_count_free(fs, &fs->fl.tfree, &fs->fl.tinode);
    }
    if (!fs->io_state)
        fs->imgsize = end > rawsize ? end : rawsize;
    return 0;
}

static int v7fs_open_buf(filsys_edition_t *fs, const char *path, int readonly,
              const filsys_desc_t *proto, uint64_t offset, uint8_t *sb) {
    struct {
        uint8_t probe[512];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = v7fs_open_buf_with(fs, path, readonly, proto, offset, sb, b->probe);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* v7fs_open proper: the block buffers on the heap, not the stack
 * (a kernel stack is small; see docs/native-drivers.md). */
int v7fs_open(filsys_edition_t *fs, const char *path, int readonly,
              const filsys_desc_t *proto, uint64_t offset)
{
    uint8_t *sb = filsys_alloc(FILSYS_AL_BLOCK, V7_MAXBSIZE, 0);
    if (!sb) {
        filsys_free(FILSYS_AL_BLOCK, sb, V7_MAXBSIZE);
        return -ENOMEM;
    }
    int r = v7fs_open_buf(fs, path, readonly, proto, offset, sb);
    filsys_free(FILSYS_AL_BLOCK, sb, V7_MAXBSIZE);
    return r;
}

int v7fs_close(filsys_edition_t *fs) {
    int rc = 0;
    if (fs->fd >= 0 || fs->io_state) {   /* a file, or a bound transport */
        /* The superblock is flushed once here, not per alloc/free: V7's kernel
         * syncs the superblock periodically rather than on every block handoff,
         * and batching avoids one 512-byte pwrite per freed block on truncate.
         * The clean/dirty s_fmod transition is mark_dirty/mark_clean's job, not
         * the close's: a fsck repair opens read-write and must be able to close
         * without clearing s_fmod (a partial repair leaves the image inconsistent
         * and a clean flag would make the next check skip it). */
        if (!fs->readonly)
            rc = flush_fs(fs);
        filsys_host_detach(fs);
    }
    filsys_io_release(fs);
    filsys_scratch_free(fs);
    filsys_free(FILSYS_AL_MOUNT, fs->v8_bits, (size_t)(fs->v8_nbits + 7) / 8);
    fs->v8_bits = NULL;
    return rc;
}

int v7fs_sync(filsys_edition_t *fs) {
    if (fs->readonly)
        return 0;
    return flush_fs(fs);
}

int v7fs_mark_dirty(filsys_edition_t *fs) {
    if (fs->readonly)
        return 0;
    fs->fmod = 1;
    return flush_fs(fs);
}

static int v7fs_mark_clean(filsys_edition_t *fs) {
    if (fs->readonly)
        return 0;
    fs->fmod = 0;
    return flush_fs(fs);
}

/* ---- block io ---------------------------------------------------------- */

/* The default transport, filsys_io_file, is in filsys_dev.c with the other
 * host-file code. */

int v7fs_read_block(filsys_edition_t *fs, filsys_bno_t bno, uint8_t *buf) {
    uint64_t off = fs->base + (uint64_t)bno * fs->desc.bsize;
    if (filsys_check_range(fs, off, fs->desc.bsize))
        return -EINVAL;
    return fs->io->read(fs, buf, fs->desc.bsize, (off_t)off);
}

int v7fs_write_block(filsys_edition_t *fs, filsys_bno_t bno, const uint8_t *buf) {
    if (fs->readonly)
        return -EROFS;
    uint64_t off = fs->base + (uint64_t)bno * fs->desc.bsize;
    if (filsys_check_range(fs, off, fs->desc.bsize))
        return -EINVAL;
    return fs->io->write(fs, buf, fs->desc.bsize, (off_t)off);
}

/* ---- RetroBSD's superblock ----------------------------------------------
 * The swap area (fs_swapsz) is inode 4's ordinary blocks, and the field is
 * kept as read, as is everything else filsys has no use for. */

int retrobsd_sb_decode(filsys_edition_t *fs, const uint8_t *sb) {
    uint32_t (*get32)(const uint8_t *) = fs->desc.bo->get32;
    uint32_t nfree = get32(sb + RETRO_NFREE), ninode = get32(sb + RETRO_NINODE);
    if (get32(sb) != RETRO_MAGIC1 || get32(sb + RETRO_END) != RETRO_MAGIC2 ||
        nfree > RETRO_NICFREE || ninode > RETRO_NICINOD)
        return -EINVAL;
    fs->isize = get32(sb + RETRO_ISIZE);
    fs->fsize = get32(sb + RETRO_FSIZE);
    fs->fl.nfree = (uint16_t)nfree;
    for (int i = 0; i < RETRO_NICFREE; i++)
        fs->fl.free[i] = get32(sb + RETRO_FREE + 4 * i);
    fs->fl.ninode = (uint16_t)ninode;
    for (int i = 0; i < RETRO_NICINOD; i++)
        fs->fl.inode[i] = get32(sb + RETRO_INODE + 4 * i);
    fs->fmod = get32(sb + RETRO_FMOD) != 0;
    fs->time = get32(sb + RETRO_TIME);
    fs->fl.tfree = get32(sb + RETRO_TFREE);
    fs->fl.tinode = get32(sb + RETRO_TINODE);
    fs->fl.disk_tfree = fs->fl.tfree;
    fs->fl.disk_tinode = fs->fl.tinode;
    fs->fl.disk_time = fs->time;
    fs->fl.has_totals = 1;
    return 0;
}

int retrobsd_sb_encode(filsys_edition_t *fs, uint8_t *sb) {
    void (*put32)(uint8_t *, uint32_t) = fs->desc.bo->put32;
    put32(sb, RETRO_MAGIC1);
    put32(sb + RETRO_ISIZE, fs->isize);
    put32(sb + RETRO_FSIZE, (uint32_t)fs->fsize);
    put32(sb + RETRO_NFREE, fs->fl.nfree);
    for (int i = 0; i < RETRO_NICFREE; i++)
        put32(sb + RETRO_FREE + 4 * i, (uint32_t)fs->fl.free[i]);
    put32(sb + RETRO_NINODE, fs->fl.ninode);
    for (int i = 0; i < RETRO_NICINOD; i++)
        put32(sb + RETRO_INODE + 4 * i, fs->fl.inode[i]);
    put32(sb + RETRO_FMOD, fs->fmod != 0);
    put32(sb + RETRO_TIME, (uint32_t)filsys_now());
    put32(sb + RETRO_TFREE, (uint32_t)fs->fl.tfree);
    put32(sb + RETRO_TINODE, fs->fl.tinode);
    put32(sb + RETRO_END, RETRO_MAGIC2);
    return 0;
}

/* RetroBSD's struct dinode has 32-bit ids, so its size and addresses lie four
 * bytes further on than 2.11BSD's.  A device's number is the second address
 * (the first is I_dummy); in core it is addr[0], as everywhere. */
static int retro_is_device(uint32_t mode) {
    return (mode & BSD211_IFMT) == BSD211_IFCHR || (mode & BSD211_IFMT) == BSD211_IFBLK;
}

static void retrobsd_inode_decode(const filsys_edition_t *fs, const uint8_t *d,
                                  v7_inode_t *ip) {
    uint32_t (*get32)(const uint8_t *) = fs->desc.bo->get32;
    ip->mode  = fs->desc.bo->get16(d + 0);
    ip->nlink = (int16_t)fs->desc.bo->get16(d + 2);
    ip->uid   = get32(d + 4);
    ip->gid   = get32(d + 8);
    ip->size  = get32(d + 12);
    for (int i = 0; i < BSD211_NIADDR; i++)
        ip->addr[i] = get32(d + 16 + 4 * i);
    if (retro_is_device(ip->mode)) {
        ip->addr[0] = ip->addr[1];
        ip->addr[1] = 0;
    }
    ip->atime = get32(d + 52);
    ip->mtime = get32(d + 56);
    ip->ctime = get32(d + 60);
}

static void retrobsd_inode_encode(const filsys_edition_t *fs, uint8_t *d,
                                  const v7_inode_t *ip) {
    void (*put32)(uint8_t *, uint32_t) = fs->desc.bo->put32;
    int dev = retro_is_device(ip->mode);
    fs->desc.bo->put16(d + 0, (uint16_t)ip->mode);
    fs->desc.bo->put16(d + 2, (uint16_t)ip->nlink);
    put32(d + 4, (uint32_t)ip->uid);
    put32(d + 8, (uint32_t)ip->gid);
    put32(d + 12, (uint32_t)ip->size);
    for (int i = 0; i < BSD211_NIADDR; i++)
        put32(d + 16 + 4 * i, dev ? (i == 1 ? (uint32_t)ip->addr[0] : 0)
                                  : (uint32_t)ip->addr[i]);
    if (!ip->mode)
        memset(d + 44, 0, 8);   /* di_reserved and di_flags die with the file */
    put32(d + 52, filsys_time32(ip->atime));
    put32(d + 56, filsys_time32(ip->mtime));
    put32(d + 60, filsys_time32(ip->ctime));
}

/* ---- superblock persistence --------------------------------------------- */

int v7fs_super_write(filsys_edition_t *fs)
{
    uint8_t *sb = filsys_scratch(fs, SC_SUPER_WRITE_SB, V7_MAXBSIZE);
    if (!sb)
        return -ENOMEM;

    if (fs->readonly)
        return 0;
    /* Read the current block to preserve the fields we don't maintain
     * (s_tfree, s_tinode, s_m, s_n, s_fname, s_fpack, ...).  System V keeps the
     * superblock at a fixed byte offset (512), not block 1. */
    if (fs->desc.dyn_bsize
            ? fs->io->read(fs, sb, 512, 512 + (off_t)fs->base)
            : v7fs_read_block(fs, v7_superb(fs), sb))
        return -EIO;
    void (*put16)(uint8_t *, uint16_t) = fs->desc.bo->put16;
    void (*put32)(uint8_t *, uint32_t) = fs->desc.bo->put32;
    if (fs->desc.sb_encode) {
        /* V8-family: the rearranged superblock is encoded by its own codec. */
        fs->desc.sb_encode(fs, sb);
    } else if (fs->desc.isize_count) {
        /* V6: a 16-bit superblock (s_fsize and the free cache are 2 bytes), and
         * no s_tfree/s_tinode -- those totals are recomputed on open. */
        put16(sb + 0, fs->isize);
        put16(sb + 2, (uint16_t)fs->fsize);
        put16(sb + 4, fs->fl.nfree);
        for (int i = 0; i < fs->desc.nicfree; i++)
            put16(sb + 6 + 2 * i, (uint16_t)fs->fl.free[i]);
        put16(sb + 206, fs->fl.ninode);
        for (int i = 0; i < fs->desc.nicinod; i++)
            put16(sb + 208 + 2 * i, fs->fl.inode[i]);
        put32(sb + 412, (uint32_t)filsys_now());   /* s_time[2] */
        sb[410] = (uint8_t)(fs->fmod != 0);              /* s_fmod */
    } else {
        put16(sb + 0, fs->isize);
        put32(sb + sb_fsize_off(fs->desc.pack4), (uint32_t)fs->fsize);
        put16(sb + sb_nfree_off(fs->desc.pack4), fs->fl.nfree);
        for (int i = 0; i < fs->desc.nicfree; i++)
            put32(sb + sb_free_off(fs->desc.pack4) + 4 * i, (uint32_t)fs->fl.free[i]);
        put16(sb + sb_ninode_off(fs->desc.pack4, fs->desc.nicfree), fs->fl.ninode);
        for (int i = 0; i < V7_NICINOD; i++)
            put16(sb + sb_inode_off(fs->desc.pack4, fs->desc.nicfree) + 2 * i, fs->fl.inode[i]);
        uint32_t now = (uint32_t)filsys_now();
        put32(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree), now);  /* s_time */
        if (fs->desc.clean_off)
            sb[fs->desc.clean_off] = fs->fmod ? 0 : 0106;   /* Xenix s_clean */
        sb[sb_time_off(fs->desc.pack4, fs->desc.nicfree) - fs->desc.fmod_back] = (uint8_t)(fs->fmod != 0); /* s_fmod */
        if (fs->desc.has_state)
            put32(sb + V7_SYSV_STATE_OFF,     /* s_state (R4 only), as s5vfsops.c */
                  fs->fmod ? (uint32_t)V7_SYSV_STATE_ACTIVE
                           : (uint32_t)V7_SYSV_STATE_CLEAN - now);
        /* 32V's totals too: no kernel keeps them (neither V7's nor 32V's alloc.c
         * touches them), but icheck -s writes them, and so does a rebuild here. */
        if (!fs->desc.pack4 || fs->desc.magic || v7_icheck_edition(fs)) {
            int toff = sb_tfree_off(fs->desc.pack4, fs->desc.nicfree, fs->desc.has_dinfo);
            put32(sb + toff, (uint32_t)fs->fl.tfree);        /* s_tfree */
            put16(sb + toff + 4, (uint16_t)fs->fl.tinode);   /* s_tinode */
        }
        if (v7_icheck_edition(fs)) {
            put16(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree) + 10, fs->m);  /* s_m */
            put16(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree) + 12, fs->n);  /* s_n */
        }
        if (v7_spaced(&fs->desc)) {
            int at = sb_time_off(fs->desc.pack4, fs->desc.nicfree) + (fs->desc.has_dinfo ? 4 : 10);
            put16(sb + at, fs->m);          /* s_m, fs_step, s_dinfo[0] */
            put16(sb + at + 2, fs->n);      /* s_n, fs_cyl, s_dinfo[1] */
        }
        if (sysv_dinfo_edition(fs)) {
            put16(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree) + 4, fs->m);   /* s_dinfo[0] */
            put16(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree) + 6, fs->n);   /* s_dinfo[1] */
        }
        if (fs->desc.interleave) {
            put16(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree) + 10, fs->m);
            put16(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree) + 12, fs->n);
            put32(sb + sb_time_off(fs->desc.pack4, fs->desc.nicfree) + 26, fs->unique);
        }
    }
    if (fs->desc.dyn_bsize
            ? fs->io->write(fs, sb, 512, 512 + (off_t)fs->base)
            : v7fs_write_block(fs, v7_superb(fs), sb))
        return -EIO;
    fs->fl_dirty = 0;   /* the on-disk free list now matches the in-core one */
    return 0;
}

/* The V8-family block allocator (alloc_v8bitmap.c): inode allocation is the
 * shared free-list cache, the block side is the bitmap. */
const alloc_ops_t v8_bitmap_alloc_ops = {
    .balloc = v8_bitmap_balloc,
    .bfree  = v8_bitmap_bfree,
    .ialloc = v7fs_ialloc,
    .ifree  = v7fs_ifree,
    .sync   = v8_bitmap_sync,
};

/* ---- inode io ---------------------------------------------------------- */

int v7fs_read_inode(filsys_edition_t *fs, uint32_t ino, v7_inode_t *ip)
{
    uint8_t *raw = filsys_scratch(fs, SC_READ_INODE_RAW, V7_MAXBSIZE);
    if (!raw)
        return -ENOMEM;

    if (ino == 0)
        return -EINVAL;
    filsys_bno_t bno = v7_itod(fs, ino);
    uint32_t off = v7_itoo(fs, ino);
    if (bno >= fs->isize)   /* i-list lives in blocks 2..s_isize-1 */
        return -EINVAL;
    if (v7fs_read_block(fs, bno, raw))
        return -EIO;
    const uint8_t *d = raw + off * fs->desc.inode_size;
    uint16_t (*get16)(const uint8_t *) = fs->desc.bo->get16;
    uint32_t (*get32)(const uint8_t *) = fs->desc.bo->get32;
    uint32_t (*get24)(const uint8_t *) = fs->desc.bo->get24;
    memset(ip, 0, sizeof(*ip));
    ip->ino   = ino;
    if (sb_is_retrobsd(&fs->desc)) {
        retrobsd_inode_decode(fs, d, ip);
        return 0;
    }
    ip->mode  = get16(d + 0);
    ip->nlink = (int16_t)get16(d + 2);   /* a signed word */
    ip->uid   = get16(d + 4);
    ip->gid   = get16(d + 6);
    ip->size  = get32(d + 8);
    for (int i = 0; i < fs->desc.niaddr; i++)
        ip->addr[i] = fs->desc.addr_width == 4
                    ? get32(d + 12 + 4 * i)
                    : get24(d + 12 + 3 * i);
    ip->atime = get32(d + 52);
    ip->mtime = get32(d + 56);
    ip->ctime = get32(d + 60);
    return 0;
}

int v7fs_write_inode(filsys_edition_t *fs, uint32_t ino, const v7_inode_t *ip)
{
    uint8_t *raw = filsys_scratch(fs, SC_WRITE_INODE_RAW, V7_MAXBSIZE);
    if (!raw)
        return -ENOMEM;

    if (ino == 0)
        return -EINVAL;
    /* Allocator state before reference: a block or inode allocated since the
     * last superblock flush is still listed free on disk.  Flush it first so
     * this inode's reference to it cannot leave it both free and referenced
     * (aliasing, which nothing repairs). */
    if (fs->fl_dirty) {
        int rc = v7fs_super_write(fs);
        if (rc)
            return rc;
    }
    filsys_bno_t bno = v7_itod(fs, ino);
    uint32_t off = v7_itoo(fs, ino);
    if (bno >= fs->isize)
        return -EINVAL;
    if (v7fs_read_block(fs, bno, raw))
        return -EIO;
    uint8_t *d = raw + off * fs->desc.inode_size;
    void (*put16)(uint8_t *, uint16_t) = fs->desc.bo->put16;
    void (*put32)(uint8_t *, uint32_t) = fs->desc.bo->put32;
    void (*put24)(uint8_t *, uint32_t) = fs->desc.bo->put24;
    if (sb_is_retrobsd(&fs->desc)) {
        retrobsd_inode_encode(fs, d, ip);
        return v7fs_write_block(fs, bno, raw);
    }
    put16(d + 0, (uint16_t)ip->mode);
    put16(d + 2, (uint16_t)ip->nlink);
    put16(d + 4, (uint16_t)ip->uid);
    put16(d + 6, (uint16_t)ip->gid);
    put32(d + 8, (uint32_t)ip->size);
    for (int i = 0; i < fs->desc.niaddr; i++) {
        if (fs->desc.addr_width == 4)
            put32(d + 12 + 4 * i, (uint32_t)ip->addr[i]);
        else
            put24(d + 12 + 3 * i, (uint32_t)ip->addr[i]);
    }
    put32(d + 52, filsys_time32(ip->atime));
    put32(d + 56, filsys_time32(ip->mtime));
    put32(d + 60, filsys_time32(ip->ctime));
    return v7fs_write_block(fs, bno, raw);
}

/* ---- file data ---------------------------------------------------------- */

/* A hole in a regular file reads as zeros.  A directory has none: the kernel
 * writes it block by block from its start, so a hole there is damage, and
 * reading it is an error, not an empty block (filsys_dir_read). */
static ssize_t file_read(filsys_edition_t *fs, v7_inode_t *ip, uint8_t *buf, size_t size,
                         off_t off, int holes_ok);

ssize_t filsys_file_read(filsys_edition_t *fs, v7_inode_t *ip, uint8_t *buf, size_t size, off_t off) {
    ssize_t done;
    if (fs->desc.ops->inode->inline_read &&
        fs->desc.ops->inode->inline_read(fs, ip, buf, size, off, &done))
        return done;
    return file_read(fs, ip, buf, size, off, 1);
}

ssize_t filsys_dir_read(filsys_edition_t *fs, v7_inode_t *ip, uint8_t *buf, size_t size, off_t off) {
    return file_read(fs, ip, buf, size, off, 0);
}

static ssize_t file_read(filsys_edition_t *fs, v7_inode_t *ip, uint8_t *buf, size_t size,
                         off_t off, int holes_ok)
{
    uint8_t *blk = filsys_scratch(fs, SC_FILE_READ_BLK, filsys_bufsize(fs));
    if (!blk)
        return -ENOMEM;

    if (off < 0)
        return -EINVAL;
    if ((uint64_t)off >= ip->size)
        return 0;
    uint64_t remaining = ip->size - (uint64_t)off;
    if (size > remaining)
        size = (size_t)remaining;

    size_t done = 0;
    while (done < size) {
        filsys_bno_t lbn  = filsys_div((unsigned long long)(off + (off_t)done), fs->desc.bsize);
        uint32_t boff = filsys_mod((unsigned long long)(off + (off_t)done), fs->desc.bsize);
        filsys_bno_t pbn;
        if (fs->desc.ops->inode->bmap(fs, ip, lbn, 0, &pbn))
            return -EIO;
        if (pbn == 0) {
            if (!holes_ok)
                return -EIO;                  /* a directory block that does not exist */
            memset(blk, 0, fs->desc.bsize);   /* sparse hole */
        } else if (fs->desc.ops->blk_get(fs, pbn, blk)) {
            return -EIO;
        }
        size_t n = fs->desc.bsize - boff;
        if (n > size - done)
            n = size - done;
        memcpy(buf + done, blk + boff, n);
        done += n;
    }
    return (ssize_t)done;
}

ssize_t filsys_file_write(filsys_edition_t *fs, v7_inode_t *ip, const uint8_t *buf, size_t size, off_t off);

static ssize_t filsys_file_write_buf(filsys_edition_t *fs, v7_inode_t *ip, const uint8_t *buf, size_t size, off_t off, uint8_t *blk)
{
    if (off < 0)
        return -EINVAL;

    size_t done = 0;
    while (done < size) {
        filsys_bno_t lbn  = filsys_div((unsigned long long)(off + (off_t)done), fs->desc.bsize);
        uint32_t boff = filsys_mod((unsigned long long)(off + (off_t)done), fs->desc.bsize);
        filsys_bno_t pbn;
        int rc = fs->desc.ops->inode->bmap(fs, ip, lbn, 1, &pbn);
        if (rc)
            return rc;   /* -EIO (allocator commit) or -ENOSPC or -EFBIG */
        if (pbn == 0)
            return -ENOSPC;

        if (fs->desc.ops->blk_get(fs, pbn, blk))
            return -EIO;

        size_t n = fs->desc.bsize - boff;
        if (n > size - done)
            n = size - done;
        memcpy(blk + boff, buf + done, n);
        if (fs->desc.ops->blk_put(fs, pbn, blk))
            return -EIO;
        done += n;
    }
    if ((uint64_t)off + size > ip->size)
        ip->size = (uint64_t)off + size;
    int rc = fs->desc.ops->inode->write_inode(fs, ip->ino, ip);
    if (rc)
        return rc;   /* the inode write failed: don't report a partial write */
    return (ssize_t)done;
}

/* The block buffer is the mount's: a kernel stack is small. */
ssize_t filsys_file_write(filsys_edition_t *fs, v7_inode_t *ip, const uint8_t *buf, size_t size, off_t off)
{
    /* The count written is returned signed.  A 32-bit host can ask for more
     * than that holds, and a format with a ceiling above 4 GB (UFS1) would
     * take it and read on past the caller's buffer. */
    if (size > (size_t)-1 / 2)
        return -EFBIG;
    uint8_t *blk = filsys_scratch(fs, SC_FILE_WRITE_BLK, filsys_bufsize(fs));
    if (!blk)
        return -ENOMEM;
    /* Where the last block may be part of one, a write that grows the file
     * and reaches that block or past it, or one that fills a hole there,
     * works on a whole block and cuts it to size after.  A write inside the
     * file leaves the other fragments of the block as it read them, and needs
     * no free space (a full volume must still take a directory's removals). */
    const struct filsys_inode_ops *io = fs->desc.ops->inode;
    uint64_t oldsize = ip->size;
    int tail = 0;
    if (io->widen_tail && off >= 0 && size > 0) {
        filsys_bno_t last = oldsize ? filsys_div(oldsize - 1, fs->desc.bsize) : 0;
        uint64_t end = (uint64_t)off + size;
        if (!oldsize || end > oldsize)
            tail = !oldsize || end > last * fs->desc.bsize;
        else
            tail = end > last * fs->desc.bsize &&
                   last < (filsys_bno_t)fs->desc.ndaddr && !ip->addr[last];
    }
    ssize_t r = tail ? io->widen_tail(fs, ip) : 0;
    if (r == -ENOSPC && io->grow_tail && oldsize) {
        /* no block: perhaps the fragments for a write within the last one,
         * which is then a write inside the file */
        int rc = io->grow_tail(fs, ip, (uint64_t)off + size);
        if (!rc) {
            tail = 0;
            return filsys_file_write_buf(fs, ip, buf, size, off, blk);
        }
        r = rc;
    }
    if (r)
        tail = 0;   /* not widened: trimming would free what is not ours */
    else
        r = filsys_file_write_buf(fs, ip, buf, size, off, blk);
    if (tail) {
        /* after a failure the size is the old one, and the tail goes back */
        int rc = io->trim_tail(fs, ip, UINT64_MAX, NULL);
        if (!rc)
            rc = io->write_inode(fs, ip->ino, ip);
        if (rc && r >= 0)
            r = rc;
    }
    return r;
}

/* Classify an inode's mode into a checker state (the low three type bits). */
static uint8_t v7_inode_state(filsys_edition_t *fs, uint32_t ino, uint32_t mode) {
    (void)ino;
    if (mode == 0)
        return FILSYS_IN_UNALLOC;
    switch (mode & V7_IFMT) {
    case V7_IFDIR: return FILSYS_IN_IDIR;
    case V7_IFREG: case V8_IFLNK: return FILSYS_IN_IREG;
    /* V7's multiplexed files were gone by System III; a System V or Xenix
     * volume (one with a magic word) has none, but may hold Xenix named
     * files, whose di_rdev holds their kind and no block. */
    case V7_IFCHR: return FILSYS_IN_ICHR;
    case V7_IFBLK: return FILSYS_IN_IBLK;
    case V7_IFMPC: return fs->desc.magic ? FILSYS_IN_UNKNOWN : FILSYS_IN_ICHR;
    case V7_IFMPB: return fs->desc.magic ? FILSYS_IN_UNKNOWN : FILSYS_IN_IBLK;
    case V7_IFNAM: return fs->desc.magic ? FILSYS_IN_ICHR : FILSYS_IN_UNKNOWN;
    case V7_IFIFO: return FILSYS_IN_IPIPE;
    default: return FILSYS_IN_UNKNOWN;
    }
}

static uint32_t v7_maxino(filsys_edition_t *fs)    { return v7_maxinode(fs); }
static filsys_bno_t v7_data_start(filsys_edition_t *fs) { return v7_data_first(fs); }
static filsys_bno_t v7_data_end(filsys_edition_t *fs) {
    /* The out-of-superblock bitmap's blocks sit at the tail as metadata, not
     * free or data blocks; exclude them from the checker's data band. */
    return fs->fsize - fs->v8_nblks;
}

int v7fs_check(filsys_edition_t *fs, v7_check_t *rep, int mode) {
    return filsys_check_common(&fs->desc, fs, rep, mode);
}

/* ---- ops table ----------------------------------------------------------
 * Each op takes `void *` (the backend state).  The adapters forward to the
 * typed backend function; the `void *` argument converts implicitly to
 * filsys_edition_t*, so there is no cast anywhere. */

static uint32_t v7fs_blocksize_op(const filsys_desc_t *fs) {
    return ((const filsys_edition_t *)fs)->desc.bsize;
}

static void v7fs_statfs_op(filsys_edition_t *fs, filsys_statfs_t *st) {
    filsys_edition_t *v7 = fs;
    st->blocks = v7->fsize;
    st->bfree = st->bavail = v7->fl.tfree;
    st->files = v7_maxinode(v7);
    st->ffree = v7->fl.tinode;
}
/* ---- read-only superblock probes (Fold 1) ---------------------------------
 * Moved from findfs.filsys.c and reworked to read through `io` and to derive
 * the layout from the edition descriptor (`fmt->pack4`/`magic`/`bsize`/`bo`/
 * `nicfree`/`sb_decode`) and the shared sb_*_off() helpers, so the probe and
 * the superblock reader in v7fs_open agree on every field offset by
 * construction rather than by hand-copied constants.  Each probe returns 1
 * (validated, res->class set), 2 (near-miss, res->why set) or 0 (not this
 * format). */

static int probe_walk_chain(filsys_edition_t *fmt, const filsys_io_t *io,
                            filsys_bno_t head, filsys_bno_t isize, filsys_bno_t fsize,
                            uint64_t base, int bsize, int nicfree, int wid,
                            uint16_t (*g16)(const uint8_t *),
                            uint32_t (*g32)(const uint8_t *), int nfree_wid,
                            int fb_free, uint32_t *segs, const char **why)
{
    filsys_bno_t hops = 0, next = 0;
    uint8_t *buf = filsys_alloc(FILSYS_AL_BLOCK, (size_t)bsize, 0);
    uint8_t *seen = filsys_alloc(FILSYS_AL_SCRATCH, (size_t)((fsize + 7) / 8), 1);
    *segs = 0;
    *why = NULL;
    if (!buf || !seen) {
        *why = "out of memory";
        filsys_free(FILSYS_AL_BLOCK, buf, (size_t)bsize);
        filsys_free(FILSYS_AL_SCRATCH, seen, (size_t)((fsize + 7) / 8));
        return -1;
    }
    while (head != 0) {
        if (head < isize || head >= fsize)        { *why = "chain leaves fs"; break; }
        if (hops++ > (uint32_t)filsys_div(fsize, nicfree)) { *why = "chain too long"; break; }
        if (seen[head >> 3] & (1u << (head & 7))) { *why = "chain cycles"; break; }
        seen[head >> 3] |= (uint8_t)(1u << (head & 7));
        if (io->read(fmt, buf, bsize, (off_t)(base + (uint64_t)head * bsize)) != 0) {
            *why = "chain read error"; break;
        }
        uint32_t nfree = nfree_wid == 4 ? g32(buf + 0) : g16(buf + 0);
        /* Coherent ends its chain with a block whose count is 0: its bfree
         * writes the first block freed into an empty list that way, and
         * balloc stops there (coh.386/fs2.c).  The V7 family ends with a 0
         * entry instead, so a count of 0 is damage there. */
        if (nfree == 0 && nicfree == V7_COH_NICFREE) {
            (*segs)++;
            break;
        }
        if (nfree < 1 || nfree > (uint32_t)nicfree) { *why = "bad segment nfree"; break; }
        int bad = 0;
        next = 0;
        for (uint32_t i = 0; i < nfree; i++) {
            filsys_bno_t blk = wid == 2 ? g16(buf + fb_free + 2 * i)
                                    : g32(buf + fb_free + 4 * i);
            if (i == 0)
                next = blk;
            else if (blk != 0 && (blk < isize || blk >= fsize)) { bad = 1; break; }
        }
        if (bad) { *why = "chain entry out of range"; break; }
        head = next;
        (*segs)++;
    }
    int rc = *why ? -1 : 0;
    filsys_free(FILSYS_AL_BLOCK, buf, (size_t)bsize);
    filsys_free(FILSYS_AL_SCRATCH, seen, (size_t)((fsize + 7) / 8));
    return rc;
}

static int probe_root_ok(filsys_edition_t *fmt, const filsys_io_t *io,
                         uint64_t base, int bsize,
                         uint16_t (*g16)(const uint8_t *),
                         uint32_t (*g32)(const uint8_t *), const char **why)
{
    uint8_t ib[128];
    if (io->read(fmt, ib, sizeof ib, (off_t)(base + (uint64_t)2 * bsize)) != 0) {
        *why = "cannot read i-list"; return -1;
    }
    const uint8_t *d = ib + 64;
    uint16_t mode = g16(d + 0);
    if ((mode & 0170000) != 0040000) { *why = "root inode is not a directory"; return -1; }
    uint32_t size = g32(d + 8);
    if (size == 0)                    { *why = "root inode size 0"; return -1; }
    if (size % 16 != 0)               { *why = "root inode size not dirent-aligned"; return -1; }
    return 0;
}

/* ---- V8-family traversal helpers (Eighth/Ninth/Tenth Edition) ------------- */

static int probe_v8_ilist_ok(filsys_edition_t *fmt, const filsys_io_t *io,
                             uint64_t base, int bsize, filsys_bno_t isize,
                             filsys_bno_t fsize, int le, uint32_t maxino, const char **why);

static int probe_v8_ilist_ok_buf(filsys_edition_t *fmt, const filsys_io_t *io,
                             uint64_t base, int bsize, filsys_bno_t isize,
                             filsys_bno_t fsize, int le, uint32_t maxino, const char **why, uint8_t *blk)
{
    uint32_t inopb = (uint32_t)bsize / 64;
    uint32_t niblk = (maxino + inopb - 1) / inopb;
    uint16_t (*g16)(const uint8_t *) = le ? bo_get16le : bo_get16be;
    uint32_t (*g24)(const uint8_t *) = le ? bo_get24le : bo_get24be;
    for (uint32_t b = 0; b < niblk; b++) {
        if (io->read(fmt, blk, bsize, (off_t)(base + (uint64_t)(2 + b) * bsize)) != 0) {
            *why = "cannot read i-list"; return -1;
        }
        for (uint32_t s = 0; s < inopb; s++) {
            uint32_t ino = b * inopb + s + 1;
            if (ino > maxino)
                break;
            const uint8_t *ib = blk + s * 64;
            uint16_t type = g16(ib + 0) & 0170000;
            /* A device (020000, 060000; multiplexed 030000, 070000) keeps
             * its number where the others keep block addresses. */
            if (g16(ib + 0) == 0 || (type & 0020000))
                continue;
            for (int i = 0; i < 13; i++) {
                uint32_t a = g24(ib + 12 + 3 * i);
                if (a != 0 && (a < isize || a >= fsize)) {
                    *why = "inode block address out of range";
                    return -1;
                }
            }
        }
    }
    return 0;
}

/* probe_v8_ilist_ok proper: the block buffers on the heap, not the stack
 * (a kernel stack is small; see docs/native-drivers.md). */
static int probe_v8_ilist_ok(filsys_edition_t *fmt, const filsys_io_t *io,
                             uint64_t base, int bsize, filsys_bno_t isize,
                             filsys_bno_t fsize, int le, uint32_t maxino, const char **why)
{
    uint8_t *blk = filsys_alloc(FILSYS_AL_BLOCK, V7_MAXBSIZE, 0);
    if (!blk) {
        filsys_free(FILSYS_AL_BLOCK, blk, V7_MAXBSIZE);
        *why = "out of memory";
        return -1;
    }
    int r = probe_v8_ilist_ok_buf(fmt, io, base, bsize, isize, fsize, le, maxino, why, blk);
    filsys_free(FILSYS_AL_BLOCK, blk, V7_MAXBSIZE);
    return r;
}

static int probe_v8_bitmap_count(filsys_edition_t *fmt, const filsys_io_t *io,
                                 const uint8_t *sb, uint64_t base, int bsize,
                                 filsys_bno_t isize, filsys_bno_t fsize, int le, int form,
                                 const char **why);

static int probe_v8_bitmap_count_buf(filsys_edition_t *fmt, const filsys_io_t *io,
                                 const uint8_t *sb, uint64_t base, int bsize,
                                 filsys_bno_t isize, filsys_bno_t fsize, int le, int form,
                                 const char **why, uint8_t *blk)
{
    uint32_t (*g32)(const uint8_t *) = le ? bo_get32le : bo_get32be;
    /* little-endian is the VAX's order, and its alignment */
    const struct v8_sb_layout lo = v8_sb_layout(le ? 4 : fmt->desc.long_align);
    filsys_bno_t nbits, count = 0;
    if (form == V8_FREEMAP_BIGMAP) {
        uint32_t bits_per_blk = (uint32_t)bsize * 8;
        filsys_bno_t nblks = (fsize + bits_per_blk - 1) / bits_per_blk;
        nbits = fsize;
        for (uint32_t k = 0; k < nblks; k++) {
            filsys_bno_t dblk = fsize - nblks + k;
            if (io->read(fmt, blk, bsize, (off_t)(base + (uint64_t)dblk * bsize)) != 0) {
                *why = "bitmap block read error"; return -1;
            }
            filsys_bno_t bytes = bsize;
            if (k == nblks - 1)
                bytes = (nbits - k * bits_per_blk + 7) / 8;
            for (uint32_t j = 0; j < bytes; j++) {
                uint8_t x = blk[j];
                while (x) { count += (x & 1); x >>= 1; }
            }
        }
    } else {
        nbits = fsize - isize;
        for (uint32_t w = 0; w < (nbits + 31) / 32; w++) {
            uint32_t word = g32(sb + lo.longs + 4 * w);
            for (uint32_t bit = 0; bit < 32 && w * 32 + bit < nbits; bit++)
                if (word & (1u << bit))
                    count++;
        }
    }
    return (int)count;
}

/* probe_v8_bitmap_count proper: the block buffers on the heap, not the stack
 * (a kernel stack is small; see docs/native-drivers.md). */
static int probe_v8_bitmap_count(filsys_edition_t *fmt, const filsys_io_t *io,
                                 const uint8_t *sb, uint64_t base, int bsize,
                                 filsys_bno_t isize, filsys_bno_t fsize, int le, int form,
                                 const char **why)
{
    uint8_t *blk = filsys_alloc(FILSYS_AL_BLOCK, V7_MAXBSIZE, 0);
    if (!blk) {
        filsys_free(FILSYS_AL_BLOCK, blk, V7_MAXBSIZE);
        *why = "out of memory";
        return -1;
    }
    int r = probe_v8_bitmap_count_buf(fmt, io, sb, base, bsize, isize, fsize, le, form, why, blk);
    filsys_free(FILSYS_AL_BLOCK, blk, V7_MAXBSIZE);
    return r;
}

static int probe_v8_try(filsys_edition_t *fmt, const filsys_io_t *io,
                        const uint8_t *b, uint64_t base, int bsize,
                        uint64_t nbytes, int le, uint16_t *isize, filsys_bno_t *fsize,
                        int *form, uint32_t *segs, const char **why)
{
    uint16_t (*g16)(const uint8_t *) = le ? bo_get16le : bo_get16be;
    uint32_t (*g32)(const uint8_t *) = le ? bo_get32le : bo_get32be;
    uint32_t (*g24)(const uint8_t *) = le ? bo_get24le : bo_get24be;
    /* little-endian is the VAX's order, and its alignment */
    const struct v8_sb_layout lo = v8_sb_layout(le ? 4 : fmt->desc.long_align);

    uint16_t isz = g16(b + lo.isize);
    if (isz < 3)
        return 0;
    filsys_bno_t fsz = g32(b + lo.fsize);
    uint16_t ninode = g16(b + lo.ninode);
    if (ninode > V7_NICINOD)
        return 0;
    uint32_t inopb = (uint32_t)bsize / 64;
    uint32_t maxino = (uint32_t)(isz - 2) * inopb;
    if (maxino == 0 || maxino > 65536)
        return 0;
    for (int i = 0; i < ninode; i++) {
        uint16_t ino = g16(b + lo.inode + 2 * i);
        if (ino != 0 && ino > maxino)
            return 0;
    }
    if (b[lo.fmod] > 1)
        return 0;
    filsys_bno_t tfree = g32(b + lo.tfree);
    uint16_t tinode = g16(b + lo.tinode);
    if (tfree > fsz - isz || tinode > maxino)
        return 0;
    for (int i = 0; i < 14; i++) {
        uint8_t c = b[lo.fsmnt + i];
        if (c != 0 && (c < 0x20 || c > 0x7e))
            return 0;
    }

    if (fsz <= isz || fsz > (1u << 24))
        return 0;
    if (!filsys_fits_image(base + (uint64_t)fsz * bsize, nbytes))
        return 0;

    *isize = isz; *fsize = fsz;

    uint8_t ib[128];
    if (io->read(fmt, ib, sizeof ib, (off_t)(base + 2 * (uint64_t)bsize)) != 0) {
        *why = "cannot read i-list"; return -1;
    }
    const uint8_t *d = ib + 64;
    if ((g16(d + 0) & 0170000) != 0040000) { *why = "root inode is not a directory"; return -1; }
    if (g16(d + 2) < 2)                     { *why = "root inode link count < 2"; return -1; }
    uint32_t size = g32(d + 8);
    if (size < 32 || size % 16 != 0)        { *why = "root inode size implausible"; return -1; }
    filsys_bno_t rootblk = g24(d + 12);
    if (rootblk < isz || rootblk >= fsz)    { *why = "root directory block out of range"; return -1; }
    uint8_t rd[64];
    if (io->read(fmt, rd, sizeof rd, (off_t)(base + (uint64_t)rootblk * bsize)) != 0) {
        *why = "cannot read root directory"; return -1;
    }
    if (g16(rd + 0) != 2 || rd[2] != '.' ||
        g16(rd + 16) != 2 || rd[18] != '.' || rd[19] != '.') {
        *why = "root directory entries wrong"; return -1;
    }
    if (probe_v8_ilist_ok(fmt, io, base, bsize, isz, fsz, le, maxino, why) < 0)
        return -1;

    int nicfree = (bsize == 8192) ? V8_NICFREE_LARGE : V8_NICFREE_SMALL;
    uint16_t nfree = g16(b + lo.nfree);
    uint32_t s = 0;
    const char *why_list = NULL, *why_map = NULL;
    if (nfree <= nicfree) {
        int ok = 1;
        for (int i = 0; i < nfree; i++) {
            uint32_t fb = g32(b + lo.longs + 4 * i);
            if (fb != 0 && (fb < isz || fb >= fsz)) { ok = 0; break; }
        }
        if (ok && probe_walk_chain(fmt, io, g32(b + lo.longs), isz, fsz, base, bsize,
                                   nicfree, 4, g16, g32, 4, 4, &s, &why_list) == 0) {
            *form = V8_FREEMAP_LIST;
            *isize = isz; *fsize = fsz; *segs = s;
            return 1;
        }
    }
    int fm = (b[lo.flag] == 1 && bsize == 4096) ? V8_FREEMAP_BIGMAP : V8_FREEMAP_BITMAP;
    int cnt = probe_v8_bitmap_count(fmt, io, b, base, bsize, isz, fsz, le, fm, &why_map);
    if (cnt >= 0 && (uint32_t)cnt == tfree) {
        *form = fm;
        *isize = isz; *fsize = fsz; *segs = 0;
        return 1;
    }
    *why = why_list ? why_list : (why_map ? why_map : "free space does not traverse");
    return -1;
}

static int probe_bsd211_root_dir(filsys_edition_t *fmt, const filsys_io_t *io,
                                 uint64_t base, int bsize,
                                 filsys_bno_t isz, filsys_bno_t fsz)
{
    uint8_t ib[128];
    if (io->read(fmt, ib, sizeof ib, (off_t)(base + 2 * (uint64_t)bsize)) != 0)
        return 0;
    const uint8_t *d = ib + 64;
    filsys_bno_t rootblk = bo_get32me(d + 12);
    if (rootblk < isz || rootblk >= fsz)
        return 0;
    /* an entry at a time: a directory block is too big for a kernel stack */
    enum { DIRLEN = 1024, HEAD = 8 };
    uint64_t dir = base + (uint64_t)rootblk * bsize;
    uint32_t off = 0;
    int dot = 0, dotdot = 0;
    while (off + 6 <= DIRLEN) {
        uint8_t e[HEAD] = { 0 };
        if (io->read(fmt, e, DIRLEN - off < HEAD ? DIRLEN - off : HEAD,
                     (off_t)(dir + off)) != 0)
            return 0;
        uint16_t reclen = bo_get16me(e + 2);
        uint16_t namlen = bo_get16me(e + 4);
        if (reclen < 6 || reclen % 4 != 0 || off + reclen > DIRLEN ||
            namlen < 1 || namlen > 63)
            return 0;
        if (namlen == 1 && e[6] == '.')
            dot = 1;
        else if (namlen == 2 && e[6] == '.' && e[7] == '.')
            dotdot = 1;
        off += reclen;
        if (dot && dotdot)
            return 1;
    }
    return 0;
}

/* Whether inode 2 is a directory in 2.9BSD's form, V7's: a PDP-11 inode, and
 * 16-byte entries beginning "." and "..". */
static int probe_bsd29_root_dir(filsys_edition_t *fmt, const filsys_io_t *io,
                                uint64_t base, int bsize,
                                filsys_bno_t isz, filsys_bno_t fsz)
{
    uint8_t di[3], e[32];
    if (io->read(fmt, di, sizeof di, (off_t)(base + 2 * (uint64_t)bsize + 64 + 12)) != 0)
        return 0;
    filsys_bno_t rootblk = bo_me.get24(di);
    if (rootblk < isz || rootblk >= fsz)
        return 0;
    uint64_t dir = base + (uint64_t)rootblk * bsize;
    if (io->read(fmt, e, sizeof e, (off_t)dir) != 0)
        return 0;
    return bo_get16le(e) == 2 && e[2] == '.' && !e[3] &&
           bo_get16le(e + 16) == 2 && e[18] == '.' && e[19] == '.' && !e[20];
}

/* The two share a superblock: only the root directory says which, and where
 * it says neither, both stand and the walk of the whole volume decides. */
static filsys_class_t probe_bsd29_or_211(filsys_edition_t *fmt, const filsys_io_t *io,
                                         uint64_t base, filsys_bno_t isz,
                                         filsys_bno_t fsz)
{
    if (probe_bsd211_root_dir(fmt, io, base, 1024, isz, fsz))
        return FILSYS_CLASS_BSD211;
    if (probe_bsd29_root_dir(fmt, io, base, 1024, isz, fsz))
        return FILSYS_CLASS_BSD29;
    return FILSYS_CLASS_BSD29_211;
}

/* R4 is told from R2/R3 by s_state, which R2/R3 leave as fill: clean is
 * s_state + s_time == FsOKAY, else FsACTIVE, FsBAD or FsBADBLK.  The literal
 * FsOKAY is accepted too, as filsys wrote it before it followed the kernel.
 * 2-byte-aligned ports (68k, PDP-11) never ran R4, and byte 500 is s_type. */
static filsys_class_t probe_sysv_class(const uint8_t *b, uint32_t (*g32)(const uint8_t *),
                                       int pack4) {
    if (!pack4)
        return FILSYS_CLASS_SVR2;
    uint32_t st = g32(b + V7_SYSV_STATE_OFF);
    uint32_t t = g32(b + sb_time_off(1, V7_NICFREE));
    return (st + t == (uint32_t)V7_SYSV_STATE_CLEAN || st == (uint32_t)V7_SYSV_STATE_CLEAN ||
            st == (uint32_t)V7_SYSV_STATE_ACTIVE || st == (uint32_t)V7_SYSV_STATE_BAD ||
            st == (uint32_t)V7_SYSV_STATE_BADBLK)
               ? FILSYS_CLASS_SVR4 : FILSYS_CLASS_SVR2;
}

/* ---- family probes ------------------------------------------------------- */

/* Where a free-list file system's superblock keeps what a probe checks.  The
 * i-list size is the 16 bits at 0 in all of them. */
typedef struct {
    uint32_t bsize;                     /* of the file system's blocks */
    uint16_t (*g16)(const uint8_t *);   /* the counts */
    uint32_t (*g32)(const uint8_t *);   /* 32-bit block numbers */
    uint16_t fsize_at, nfree_at, ninode_at, free_at;
    uint16_t nicfree;
    uint8_t wid;                        /* of a block number: 2 or 4 */
    uint8_t nfree_wid;                  /* bytes per df_nfree in chain block: 2 or 4 */
    uint8_t fb_free;                    /* where a chain block's numbers start */
    uint8_t min_isize;
    uint8_t data_off;                   /* added to isize for first data block (V6: 2) */
} fl_layout;

/* The layout a descriptor implies, for superblock fields packed or (pack4)
 * aligned to 4 bytes.  The probes differ only in the byte order they read in
 * and in the packing they found. */
static fl_layout fl_layout_of(const filsys_desc_t *d, uint32_t bsize, int pack4,
                              uint16_t (*g16)(const uint8_t *),
                              uint32_t (*g32)(const uint8_t *))
{
    const uint8_t wid = d->daddr_wid;
    const uint8_t nfree_wid = d->df_nfree_wid == 4 ? 4 : 2;
    const uint16_t nfree_at = pack4 ? 8 : 2 + wid;
    const uint16_t free_at = pack4 ? 12 : nfree_at + 2;
    const fl_layout l = {
        bsize, g16, g32,
        (uint16_t)sb_fsize_off(pack4), nfree_at,
        (uint16_t)(free_at + wid * d->nicfree), free_at,
        d->nicfree, wid, nfree_wid,
        (uint8_t)(nfree_wid == 4 || pack4 ? 4 : 2),
        d->isize_count ? 1 : 3,         /* V6 counts i-list blocks, */
        d->isize_count ? 2 : 0,         /* which begin at block 2 */
    };
    return l;
}

/* V6's root is inode 1, the first of the 32-byte inodes of block 2: allocated,
 * a directory, its first block (di_addr[0]) on the volume. */
static int probe_v6_root_ok(filsys_edition_t *fmt, const filsys_io_t *io, uint64_t base,
                            filsys_bno_t dstart, filsys_bno_t fsz, uint8_t *buf, const char **why)
{
    if (io->read(fmt, buf, 512, (off_t)(base + 1024)) != 0 ||
        (bo_get16le(buf) & 0160000) != 0140000 ||
        bo_get16le(buf + 8) < dstart || bo_get16le(buf + 8) >= fsz) {
        *why = "inode 1 is not a root directory";
        return -1;
    }
    return 0;
}

/* The check they share, of the superblock in sb (which is then overwritten):
 * the counts and sizes are possible, the free list leads where it may, and the
 * root is a directory.  0: not this format; 1: it is; 2: nearly, res->why
 * saying what is wrong. */
static int probe_free_list(filsys_edition_t *fmt, const filsys_io_t *io, uint64_t base,
                           uint64_t nbytes, const fl_layout *l, uint8_t *sb,
                           filsys_probe_t *res)
{
    uint16_t isz = l->g16(sb);
    uint16_t nfree = l->g16(sb + l->nfree_at), ninode = l->g16(sb + l->ninode_at);
    if (isz < l->min_isize || nfree > l->nicfree || ninode > V7_NICINOD)
        return 0;
    filsys_bno_t dstart = (filsys_bno_t)isz + l->data_off;
    filsys_bno_t fsz = l->wid == 2 ? l->g16(sb + l->fsize_at) : l->g32(sb + l->fsize_at);
    if (fsz <= dstart || !filsys_fits_image(base + (uint64_t)fsz * l->bsize, nbytes))
        return 0;
    for (int i = 0; i < nfree; i++) {
        const uint8_t *p = sb + l->free_at + l->wid * i;
        uint32_t fb = l->wid == 2 ? l->g16(p) : l->g32(p);
        if (fb != 0 && (fb < dstart || fb >= fsz))
            return 0;
    }
    filsys_bno_t head = l->wid == 2 ? l->g16(sb + l->free_at) : l->g32(sb + l->free_at);
    uint32_t segs = 0;
    const char *why = NULL;
    int bad = probe_walk_chain(fmt, io, head, dstart, fsz, base, (int)l->bsize, l->nicfree,
                               l->wid, l->g16, l->g32, l->nfree_wid, l->fb_free, &segs, &why) < 0;
    if (!bad)
        bad = (l->wid == 2 ? probe_v6_root_ok(fmt, io, base, dstart, fsz, sb, &why)
                           : probe_root_ok(fmt, io, base, (int)l->bsize, l->g16, l->g32,
                                           &why)) < 0;
    res->isize = isz; res->fsize = fsz; res->segs = segs;
    res->why = bad ? why : NULL;
    return bad ? 2 : 1;
}

/* V7/32V/Coherent/3BSD (no magic, no sb_decode, 512- or 1024-byte blocks): the
 * layout is entirely `fmt` -- pack4 shifts the 4-byte fields, nicfree names the
 * chain fan-out. */
static filsys_class_t v7_class(const filsys_desc_t *d) {
    return d->nicfree == V7_COH_NICFREE ? FILSYS_CLASS_COHERENT
         : d->nicfree == V7_BSD41_NICFREE ? FILSYS_CLASS_BSD41
         : d->pack4 ? FILSYS_CLASS_32V : FILSYS_CLASS_V7;
}

static int probe_v7_family(filsys_edition_t *fmt, const filsys_io_t *io, uint64_t base,
                           int bsize, uint64_t nbytes, filsys_probe_t *res, uint8_t *sb)
{
    if (io->read(fmt, sb, bsize, (off_t)(base + (uint64_t)bsize)) != 0)
        return 0;
    const fl_layout l = fl_layout_of(&fmt->desc, (uint32_t)bsize, fmt->desc.pack4,
                                     fmt->desc.bo->get16, fmt->desc.bo->get32);
    int r = probe_free_list(fmt, io, base, nbytes, &l, sb, res);
    if (!r)
        return 0;
    filsys_probe_class(res, v7_class(&fmt->desc));
    if (r == 1) {
        res->blocksize = bsize;
        res->conf = FILSYS_PROBE_STRUCTURAL;
    }
    return r;
}

/* Find a System V superblock's magic (sb = the 512-byte superblock): at 504
 * (4-byte-aligned fields: VAX, 3B2, i386) or at 496 (2-byte-aligned: the 68k
 * port, AT&T UNIX PC / 3B1, or PDP-11 middle-endian).  0 with *endian (0=le,
 * 1=be, 2=me) and *pack4 set on a match, -1 on none. */
int sysv_layout(const uint8_t *sb, int *endian, int *pack4) {
    static const int off[2] = { V7_SYSV_MAGIC_OFF, V7_SYSV_MAGIC_OFF2 };
    for (int i = 0; i < 2; i++) {
        *pack4 = i == 0;
        if (bo_get32le(sb + off[i]) == V7_SYSV_MAGIC) { *endian = 0; return 0; }
        if (bo_get32be(sb + off[i]) == V7_SYSV_MAGIC) { *endian = 1; return 0; }
        if (i == 1 && bo_get32me(sb + off[i]) == V7_SYSV_MAGIC) { *endian = 2; return 0; }
    }
    return -1;
}

/* System V s5fs (magic 0xfd187e20): byte order from the magic, s_type names the
 * block size.  AFS signals itself with s_nfree == 0xffff. */
static int probe_sysv(filsys_edition_t *fmt, const filsys_io_t *io, uint64_t base,
                      uint64_t nbytes, filsys_probe_t *res, uint8_t *sb)
{
    if (io->read(fmt, sb, 512, (off_t)(base + 512)) != 0)
        return 0;
    /* The 32-bit ports align daddr_t/time_t to 4 bytes (magic at 504); the
     * 68k and PDP-11 ports align them to 2 (magic at 496).  Where the magic
     * sits names the packing, as its byte order names the CPU (sysv_layout). */
    int endian, pack4;
    if (sysv_layout(sb, &endian, &pack4))
        return 0;
    int mag = pack4 ? V7_SYSV_MAGIC_OFF : V7_SYSV_MAGIC_OFF2;
    res->conf = FILSYS_PROBE_MAGIC;   /* the magic word matched */

    uint16_t (*g16)(const uint8_t *) = endian == 1 ? bo_get16be : bo_get16le;
    uint32_t (*g32)(const uint8_t *) = endian == 0 ? bo_get32le
                                     : endian == 1 ? bo_get32be : bo_get32me;

    if (g16(sb + sb_nfree_off(pack4)) == 0xffff) {
        filsys_probe_class(res, FILSYS_CLASS_AFS);
        return 1;
    }
    uint32_t t = g32(sb + mag + 4);
    int bsz = t == 1 ? 512 : t == 2 ? 1024 : t == 3 ? 2048 : 0;
    if (bsz == 0)
        return 0;
    const fl_layout l = fl_layout_of(&fmt->desc, (uint32_t)bsz, pack4, g16, g32);
    int r = probe_free_list(fmt, io, base, nbytes, &l, sb, res);
    if (!r)
        return 0;
    filsys_probe_class(res, probe_sysv_class(sb, g32, pack4));
    res->blocksize = bsz;
    if (r == 1) {
        res->byteorder = endian == 0 ? "le" : endian == 1 ? "be" : "me";
        res->arch = endian == 2 ? "pdp11" : NULL;
        res->note = pack4 ? (endian == 0 ? "LE" : "BE")
                          : (endian == 0 ? "LE, 2-byte aligned"
                             : endian == 1 ? "BE, 2-byte aligned"
                                           : "ME, 2-byte aligned");
    }
    return r;
}

/* Xenix (magic 0x2b5544 at 1016, 1024-byte blocks, LE or BE). */
static int probe_xenix(filsys_edition_t *fmt, const filsys_io_t *io, uint64_t base,
                       uint64_t nbytes, filsys_probe_t *res, uint8_t *sb)
{
    if (io->read(fmt, sb, 1024, (off_t)(base + 1024)) != 0)
        return 0;
    int le = bo_get32le(sb + 0x3F8) == V7_XEN_MAGIC;
    int be = !le && bo_get32be(sb + 0x3F8) == V7_XEN_MAGIC;
    if (!le && !be)
        return 0;
    uint16_t (*g16)(const uint8_t *) = le ? bo_get16le : bo_get16be;
    uint32_t (*g32)(const uint8_t *) = le ? bo_get32le : bo_get32be;
    res->conf = FILSYS_PROBE_MAGIC;   /* the magic word matched */
    if (g32(sb + 0x3FC) == 1) {   /* s_type S_B512 */
        filsys_probe_class(res, FILSYS_CLASS_XENIX);
        res->why = "512-byte-block Xenix (s_type 1) is not supported";
        res->blocksize = 512;
        return 2;
    }
    const fl_layout l = fl_layout_of(&fmt->desc, 1024, 0, g16, g32);
    int r = probe_free_list(fmt, io, base, nbytes, &l, sb, res);
    if (!r)
        return 0;
    filsys_probe_class(res, FILSYS_CLASS_XENIX);
    res->blocksize = 1024;
    if (r == 1) {
        res->byteorder = le ? "le" : "be";
        res->arch = be ? "68k" : NULL;
    }
    return r;
}

/* 2.9BSD / 2.11BSD (1024-byte blocks, V7-shaped, no magic): they share a
 * superblock and differ only in directory format, so the root directory
 * tells them apart. */
static int probe_bsd29(filsys_edition_t *fmt, const filsys_io_t *io, uint64_t base,
                       uint64_t nbytes, filsys_probe_t *res, uint8_t *sb)
{
    if (io->read(fmt, sb, 1024, (off_t)(base + 1024)) != 0)
        return 0;
    const fl_layout l = fl_layout_of(&fmt->desc, 1024, 0, bo_get16le, bo_get32me);
    int r = probe_free_list(fmt, io, base, nbytes, &l, sb, res);
    if (!r)
        return 0;
    filsys_probe_class(res, probe_bsd29_or_211(fmt, io, base, res->isize, res->fsize));
    res->blocksize = 1024;
    if (r == 1)
        res->conf = FILSYS_PROBE_STRUCTURAL;
    return r;
}

/* V8/V9/V10 (rearranged superblock via v8_sb_decode). */
static int probe_v8(filsys_edition_t *fmt, const filsys_io_t *io,
                    uint64_t base, int bsize, uint64_t nbytes, filsys_probe_t *res);

/* what a V8, V9 or V10 volume's probe read, in words: constant text, so that
 * each candidate keeps its own */
static const char *v8_note(int bsize, int form, int le) {
    static const char *const note[3][3][2] = {
        {
            { "1024-byte blocks, free list, BE",
              "1024-byte blocks, free list, LE" },
            { "1024-byte blocks, in-superblock bitmap, BE",
              "1024-byte blocks, in-superblock bitmap, LE" },
            { "1024-byte blocks, out-of-superblock bitmap, BE",
              "1024-byte blocks, out-of-superblock bitmap, LE" },
        },
        {
            { "4096-byte blocks, free list, BE",
              "4096-byte blocks, free list, LE" },
            { "4096-byte blocks, in-superblock bitmap, BE",
              "4096-byte blocks, in-superblock bitmap, LE" },
            { "4096-byte blocks, out-of-superblock bitmap, BE",
              "4096-byte blocks, out-of-superblock bitmap, LE" },
        },
        {
            { "8192-byte blocks, free list, BE",
              "8192-byte blocks, free list, LE" },
            { "8192-byte blocks, in-superblock bitmap, BE",
              "8192-byte blocks, in-superblock bitmap, LE" },
            { "8192-byte blocks, out-of-superblock bitmap, BE",
              "8192-byte blocks, out-of-superblock bitmap, LE" },
        },
    };
    int b = bsize == 8192 ? 2 : bsize == 4096 ? 1 : 0;
    int f = form == V8_FREEMAP_LIST ? 0 : form == V8_FREEMAP_BITMAP ? 1 : 2;
    return note[b][f][le != 0];
}

static int probe_v8_buf(filsys_edition_t *fmt, const filsys_io_t *io,
                    uint64_t base, int bsize, uint64_t nbytes, filsys_probe_t *res, uint8_t *sb)
{
    if (io->read(fmt, sb, bsize, (off_t)(base + (uint64_t)bsize)) != 0)
        return 0;
    const char *miss_why = NULL;
    uint16_t miss_isz = 0; filsys_bno_t miss_fsz = 0;
    for (int le = 1; le >= 0; le--) {
        uint16_t isz; filsys_bno_t fsz; int form; uint32_t s; const char *why_try = NULL;
        int r = probe_v8_try(fmt, io, sb, base, bsize, nbytes, le, &isz, &fsz, &form, &s, &why_try);
        if (r == 1) {
            res->isize = isz; res->fsize = fsz; res->segs = s;
            res->freemap = form;
            res->blocksize = bsize;
            res->byteorder = le ? "le" : "be";
            res->bitmap = (form != V8_FREEMAP_LIST);
            if (form == V8_FREEMAP_BIGMAP)
                filsys_probe_class(res, FILSYS_CLASS_V10_BIGMAP);
            else if (bsize == 8192)
                filsys_probe_class(res, FILSYS_CLASS_V9);
            else
                filsys_probe_class(res, bsize == 4096 ? FILSYS_CLASS_V8_4K
                                                      : FILSYS_CLASS_V8_1K);
            res->note = v8_note(bsize, form, le);
            res->conf = FILSYS_PROBE_STRUCTURAL;   /* v8_sb_decode validated the layout */
            return 1;
        }
        if (r == -1 && !miss_why) {
            miss_why = why_try; miss_isz = isz; miss_fsz = fsz;
        }
    }
    if (miss_why) {
        res->why = miss_why; res->isize = miss_isz; res->fsize = miss_fsz;
        res->segs = 0; filsys_probe_class(res, FILSYS_CLASS_V8_DAMAGED);
        return 2;
    }
    return 0;
}

/* probe_v8 proper: the block buffers on the heap, not the stack
 * (a kernel stack is small; see docs/native-drivers.md). */
static int probe_v8(filsys_edition_t *fmt, const filsys_io_t *io,
                    uint64_t base, int bsize, uint64_t nbytes, filsys_probe_t *res)
{
    uint8_t *sb = filsys_alloc(FILSYS_AL_BLOCK, V7_MAXBSIZE, 0);
    if (!sb) {
        filsys_free(FILSYS_AL_BLOCK, sb, V7_MAXBSIZE);
        return 0;
    }
    int r = probe_v8_buf(fmt, io, base, bsize, nbytes, res, sb);
    filsys_free(FILSYS_AL_BLOCK, sb, V7_MAXBSIZE);
    return r;
}

/* V6 (16-bit fields; isize_count). */
static int probe_v6(filsys_edition_t *fmt, const filsys_io_t *io,
                    uint64_t base, int bsize, uint64_t nbytes, filsys_probe_t *res)
{
    (void)bsize;
    const fl_layout l = fl_layout_of(&fmt->desc, 512, 0, bo_get16le, bo_get32le);
    uint8_t *sb = filsys_alloc(FILSYS_AL_BLOCK, V7_MAXBSIZE, 0);
    if (!sb)
        return 0;
    int r = 0;
    if (io->read(fmt, sb, 512, (off_t)(base + 512)) == 0)
        r = probe_free_list(fmt, io, base, nbytes, &l, sb, res);
    if (r) {
        filsys_probe_class(res, FILSYS_CLASS_V6);
        res->blocksize = 512;
        if (r == 1)
            res->conf = FILSYS_PROBE_STRUCTURAL;
    }
    filsys_free(FILSYS_AL_BLOCK, sb, V7_MAXBSIZE);
    return r;
}

/* RetroBSD: two magic words, then the counts, the free list and the root. */
static int probe_retrobsd(filsys_edition_t *fmt, const filsys_io_t *io, uint64_t base,
                          uint64_t nbytes, filsys_probe_t *res, uint8_t *sb)
{
    if (io->read(fmt, sb, BSD211_BSIZE, (off_t)base) != 0 ||
        bo_get32le(sb) != RETRO_MAGIC1 || bo_get32le(sb + RETRO_END) != RETRO_MAGIC2)
        return 0;
    uint32_t isz = bo_get32le(sb + RETRO_ISIZE), fsz = bo_get32le(sb + RETRO_FSIZE);
    uint32_t nfree = bo_get32le(sb + RETRO_NFREE);
    uint32_t head = bo_get32le(sb + RETRO_FREE);
    const char *why = NULL;
    uint32_t segs = 0;

    res->blocksize = BSD211_BSIZE;
    res->conf = FILSYS_PROBE_MAGIC;
    filsys_probe_class(res, FILSYS_CLASS_RETROBSD);
    res->isize = isz;
    res->fsize = fsz;
    if (isz < 2 || isz >= fsz || nfree > RETRO_NICFREE ||
        bo_get32le(sb + RETRO_NINODE) > RETRO_NICINOD ||
        !filsys_fits_image(base + (uint64_t)fsz * BSD211_BSIZE, nbytes))
        why = "superblock counts are impossible";
    for (uint32_t i = 0; !why && i < nfree; i++) {
        uint32_t b = bo_get32le(sb + RETRO_FREE + 4 * i);
        if (b && (b < isz || b >= fsz))
            why = "a free block lies outside the volume";
    }
    if (!why && probe_walk_chain(fmt, io, head, isz, fsz, base, BSD211_BSIZE,
                                 RETRO_NICFREE, 4, bo_get16le, bo_get32le, 4, 4,
                                 &segs, &why) >= 0)
        why = NULL;
    /* inode 2, the second of the i-list's first block */
    uint8_t di[16];
    if (!why && (io->read(fmt, di, sizeof di, (off_t)(base + BSD211_BSIZE + BSD211_INODESZ)) ||
                 (bo_get16le(di) & BSD211_IFMT) != BSD211_IFDIR || !bo_get32le(di + 12) ||
                 bo_get32le(di + 12) % BSD211_BSIZE))
        why = "root inode is not a directory";
    res->segs = segs;
    res->why = why;
    return why ? 2 : 1;
}

/* The V7-family dispatcher: route on the descriptor's magic / sb_decode / block
 * size.  One probe serves V7/32V/Coherent/Xenix/2.9BSD/SysIII/SysV/V8/V9/V10. */
static int v7_probe(filsys_edition_t *fmt, const filsys_io_t *io,
                    uint64_t base, int bsize, uint64_t nbytes, filsys_probe_t *res)
{
    memset(res, 0, sizeof *res);
    res->freemap = -1;
    if (sb_is_v8(&fmt->desc))
        return probe_v8(fmt, io, base, bsize, nbytes, res);
    uint8_t *sb = filsys_alloc(FILSYS_AL_BLOCK, V7_MAXBSIZE, 0);
    if (!sb)
        return 0;
    int r = sb_is_retrobsd(&fmt->desc) ? probe_retrobsd(fmt, io, base, nbytes, res, sb)
          : fmt->desc.magic == V7_XEN_MAGIC ? probe_xenix(fmt, io, base, nbytes, res, sb)
          : fmt->desc.magic == V7_SYSV_MAGIC ? probe_sysv(fmt, io, base, nbytes, res, sb)
          : fmt->desc.bsize == 1024 && !fmt->desc.pack4
              ? probe_bsd29(fmt, io, base, nbytes, res, sb)
              : probe_v7_family(fmt, io, base, bsize, nbytes, res, sb);
    filsys_free(FILSYS_AL_BLOCK, sb, V7_MAXBSIZE);
    return r;
}

const struct filsys_dir_ops dir_fixed = {
    .dir_iter   = v7fs_dir_iter,
    .dir_add    = v7fs_dir_add,
    .dir_remove = v7fs_dir_remove,
    .dir_lookup = v7fs_dir_lookup,
};
static const struct filsys_inode_ops inode_64 = {
    .read_inode  = v7fs_read_inode,
    .write_inode = v7fs_write_inode,
    .bmap        = filsys_bmap,
    .inode_state = v7_inode_state,
    .allocated_blocks = filsys_allocated_blocks,
};

const struct filsys_ops v7fs_ops = {
    .name        = "v7",
    .dir         = &dir_fixed,
    .inode       = &inode_64,
    .blocksize   = v7fs_blocksize_op,
    .probe       = v7_probe,
    .open        = v7fs_open,
    .close       = v7fs_close,
    .sync        = v7fs_sync,
    .mark_dirty  = v7fs_mark_dirty,
    .mark_clean  = v7fs_mark_clean,
    .read_block  = v7fs_read_block,
    .write_block = v7fs_write_block,
    .blk_get     = v7fs_read_block,
    .blk_put     = v7fs_write_block,
    .ialloc      = v7fs_ialloc,
    .ifree       = v7fs_ifree,
    .check       = filsys_check_op,
    .maxino      = v7_maxino,
    .data_start  = v7_data_start,
    .data_end    = v7_data_end,
    .walk_free   = v7_walk_free,
    .makefree    = v7fs_makefree,
    .is_clean    = filsys_is_clean,
    .statfs      = v7fs_statfs_op,
    .max_file    = filsys_max_file_op,
};

/* ---- 2.11BSD inode state and check (dirs live in dir_var.c) ------------ */

static uint8_t bsd211_inode_state(filsys_edition_t *fs, uint32_t ino, uint32_t mode) {
    (void)fs; (void)ino;
    if (mode == 0)
        return FILSYS_IN_UNALLOC;
    switch (mode & BSD211_IFMT) {
    case BSD211_IFDIR: return FILSYS_IN_IDIR;
    case BSD211_IFREG: case BSD211_IFLNK: return FILSYS_IN_IREG;
    case BSD211_IFCHR: case BSD211_IFSOCK: return FILSYS_IN_ICHR;
    case BSD211_IFBLK: return FILSYS_IN_IBLK;
    default: return FILSYS_IN_UNKNOWN;
    }
}

int bsd211_check(filsys_edition_t *fs, v7_check_t *rep, int mode) {
    return filsys_check_common(&fs->desc, fs, rep, mode);
}

/* ---- 2.11BSD ops table: the shared V7 engine + variable-length dirents ---- */

static const struct filsys_dir_ops dir_variable = {
    .dir_iter   = var_dir_iter,
    .dir_add    = bsd211_dir_add,
    .dir_remove = bsd211_dir_remove,
    .dir_lookup = bsd211_dir_lookup,
};
static const struct filsys_inode_ops inode_64_32addr = {
    .read_inode  = v7fs_read_inode,
    .write_inode = v7fs_write_inode,
    .bmap        = filsys_bmap,
    .inode_state = bsd211_inode_state,
    .allocated_blocks = filsys_allocated_blocks,
};

const struct filsys_ops bsd211fs_ops = {
    .name        = "bsd211",
    .dir         = &dir_variable,
    .probe       = v7_probe,
    .inode       = &inode_64_32addr,
    .blocksize   = v7fs_blocksize_op,
    .open        = v7fs_open,
    .close       = v7fs_close,
    .sync        = v7fs_sync,
    .mark_dirty  = v7fs_mark_dirty,
    .mark_clean  = v7fs_mark_clean,
    .read_block  = v7fs_read_block,
    .write_block = v7fs_write_block,
    .blk_get     = v7fs_read_block,
    .blk_put     = v7fs_write_block,
    .ialloc      = v7fs_ialloc,
    .ifree       = v7fs_ifree,
    .check       = filsys_check_op,
    .maxino      = v7_maxino,
    .data_start  = v7_data_start,
    .data_end    = v7_data_end,
    .walk_free   = v7_walk_free,
    .makefree    = v7fs_makefree,
    .is_clean    = filsys_is_clean,
    .statfs      = v7fs_statfs_op,
    .max_file    = filsys_max_file_op,
};

/* ======================= Sixth Edition (V6) ============================== *
 * V6 keeps V7's free-list superblock but with 16-bit block numbers (2-byte
 * free-list and indirect entries), s_isize as the *number* of i-list blocks
 * (first data block = isize+2, maxino = isize*16), a 32-byte inode, and the
 * ILARG large-file layout (7 single + 1 double indirect).  These are semantic
 * differences, so the inode/alloc/bmap/check bodies stay V6-specific and the
 * dir/file/lookup/block-IO come from the shared engine above. */

static int v6_write_inode(filsys_edition_t *fs, uint32_t ino, const v7_inode_t *ip);

/* Recompute the V7-family free-space totals (free blocks + free inodes) by
 * walking the free-list chain and the i-list.  Used for the pack4, magic-free
 * editions (32V and System III), whose on-disk s_tfree/s_tinode are unmaintained
 * and so unreliable on foreign media.  Read-only: never mutates the image. */

int v6_read_inode(filsys_edition_t *fs, uint32_t ino, v7_inode_t *ip) {
    uint8_t *raw = filsys_scratch(fs, SC_V6_READ_INODE_RAW, V6_BSIZE);
    if (!raw)
        return -ENOMEM;
    memset(raw, 0, V6_BSIZE);
    if (ino == 0)
        return -EINVAL;
    filsys_bno_t bno = v7_itod(fs, ino);
    uint32_t off = v7_itoo(fs, ino);
    if (bno >= v6_data_start(fs->isize))   /* i-list is blocks 2..s_isize+1 */
        return -EINVAL;
    if (v7fs_read_block(fs, bno, raw))
        return -EIO;
    const uint8_t *d = raw + off * fs->desc.inode_size;
    memset(ip, 0, sizeof(*ip));
    ip->ino   = ino;
    ip->mode  = fs->desc.bo->get16(d + 0);
    ip->nlink = d[2];                 /* char */
    ip->uid   = d[3];                 /* char */
    ip->gid   = d[4];                 /* char */
    ip->size  = ((uint32_t)d[5] << 16) | fs->desc.bo->get16(d + 6);
    for (int i = 0; i < fs->desc.niaddr; i++)
        ip->addr[i] = fs->desc.bo->get16(d + 8 + 2 * i);
    ip->atime = fs->desc.bo->get32(d + 24);
    ip->mtime = fs->desc.bo->get32(d + 28);
    ip->ctime = ip->mtime;            /* V6 has no ctime */
    return 0;
}

static int v6_write_inode(filsys_edition_t *fs, uint32_t ino, const v7_inode_t *ip) {
    uint8_t *raw = filsys_scratch(fs, SC_V6_WRITE_INODE_RAW, V6_BSIZE);
    if (!raw)
        return -ENOMEM;
    memset(raw, 0, V6_BSIZE);
    if (ino == 0)
        return -EINVAL;
    /* Allocator state before reference: flush the superblock before this
     * inode's reference to a newly-allocated block/inode (same rule as
     * v7fs_write_inode). */
    if (fs->fl_dirty) {
        int rc = v7fs_super_write(fs);
        if (rc)
            return rc;
    }
    filsys_bno_t bno = v7_itod(fs, ino);
    uint32_t off = v7_itoo(fs, ino);
    if (bno >= v6_data_start(fs->isize))
        return -EINVAL;
    if (v7fs_read_block(fs, bno, raw))
        return -EIO;
    uint8_t *d = raw + off * fs->desc.inode_size;
    fs->desc.bo->put16(d + 0, (uint16_t)ip->mode);
    d[2] = (uint8_t)ip->nlink;
    d[3] = (uint8_t)ip->uid;
    d[4] = (uint8_t)ip->gid;
    d[5] = (uint8_t)((ip->size >> 16) & 0xff);
    fs->desc.bo->put16(d + 6, (uint16_t)(ip->size & 0xffff));
    for (int i = 0; i < fs->desc.niaddr; i++)
        fs->desc.bo->put16(d + 8 + 2 * i, (uint16_t)ip->addr[i]);
    fs->desc.bo->put32(d + 24, filsys_time32(ip->atime));
    fs->desc.bo->put32(d + 28, filsys_time32(ip->mtime));
    return v7fs_write_block(fs, bno, raw);
}

static filsys_bno_t v6_makefree_with(filsys_edition_t *fs, filsys_chkctx_t *cx,
        uint32_t *adr, uint8_t *flg) {
    filsys_edition_t *f = fs;
    uint32_t m = 3, n = 100;
    uint32_t i, j;
    i = 0;
    for (j = 0; j < n; j++) {
        while (flg[i])
            i = (i + 1) % n;
        adr[j] = i + 1;
        flg[i]++;
        i = (i + m) % n;
    }

    f->fl.nfree = 0;
    f->fl.ninode = 0;
    filsys_bno_t dstart = v6_data_start(f->isize);
    uint32_t nfree = 0;
    filsys_bno_t d = f->fsize - 1;
    while (d % n)
        d++;
    for (; d > 0; d -= n) {
        for (i = 0; i < n; i++) {
            int64_t b = (int64_t)d - adr[i];
            if (b < (int64_t)dstart || b >= (int64_t)f->fsize)
                continue;
            filsys_bno_t off = (uint32_t)b - dstart;
            if (!(cx->bmap[off >> 3] & (uint8_t)(1u << (off & 7)))) {
                if (v7fs_bfree(f, (uint32_t)b))
                    cx->errors++;
                else
                    nfree++;
            }
        }
    }
    v7fs_super_write(f);
    return nfree;
}

static filsys_bno_t v6_makefree(filsys_edition_t *fs, filsys_chkctx_t *cx) {
    struct {
        uint32_t adr[100];
        uint8_t flg[100];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return 0;
    filsys_bno_t rc = v6_makefree_with(fs, cx, b->adr, b->flg);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static uint8_t v6_inode_state(filsys_edition_t *fs, uint32_t ino, uint32_t mode) {
    (void)fs; (void)ino;
    if (mode == 0)
        return FILSYS_IN_UNALLOC;
    switch (mode & V6_IFMT) {
    case V6_IFDIR: return FILSYS_IN_IDIR;
    case V6_IFCHR: return FILSYS_IN_ICHR;
    case V6_IFBLK: return FILSYS_IN_IBLK;
    case 0: return FILSYS_IN_IREG;   /* regular: no type bits set */
    default: return FILSYS_IN_UNKNOWN;
    }
}

int v6_check(filsys_edition_t *fs, v7_check_t *rep, int mode) {
    return filsys_check_common(&fs->desc, fs, rep, mode);
}

/* ---- V6 ops table: shared engine + V6 inode/bmap/check ------------------- */

static const struct filsys_inode_ops inode_32 = {
    .read_inode  = v6_read_inode,
    .write_inode = v6_write_inode,
    .bmap        = filsys_bmap,
    .inode_state = v6_inode_state,
    .allocated_blocks = filsys_allocated_blocks,
};

const struct filsys_ops v6fs_ops = {
    .name        = "v6",
    .dir         = &dir_fixed,
    .probe       = probe_v6,
    .inode       = &inode_32,
    .blocksize   = v7fs_blocksize_op,
    .open        = v7fs_open,
    .close       = v7fs_close,
    .sync        = v7fs_sync,
    .mark_dirty  = v7fs_mark_dirty,
    .mark_clean  = v7fs_mark_clean,
    .read_block  = v7fs_read_block,
    .write_block = v7fs_write_block,
    .blk_get     = v7fs_read_block,
    .blk_put     = v7fs_write_block,
    .ialloc      = v7fs_ialloc,
    .ifree       = v7fs_ifree,
    .check       = filsys_check_op,
    .maxino      = v7_maxino,
    .data_start  = v7_data_start,
    .data_end    = v7_data_end,
    .walk_free   = v7_walk_free,
    .makefree    = v6_makefree,
    .is_clean    = filsys_is_clean,
    .statfs      = v7fs_statfs_op,
    .max_file    = filsys_max_file_op,
};

/* ---- allocator vtable: the free-list cache (V6/V7/BSD211) ---------------- */

const alloc_ops_t freelist_alloc_ops = {
    .balloc = v7fs_balloc,
    .bfree  = v7fs_bfree,
    .ialloc = v7fs_ialloc,
    .ifree  = v7fs_ifree,
    .sync   = v7fs_sync,
};
