/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* alloc_ffs.c - Fast File System allocation: blocks, fragments and inodes in
 * the 4.4BSD form of cylinder group, with its summaries and cluster maps, and
 * the fragment tail of a small file.
 *
 * Only the last block of a file of no more than the direct blocks may be a
 * run of fragments.  The shared write and truncate code deals in whole blocks,
 * so before changing a file's tail it is widened to a block (ffs_widen_tail)
 * and afterwards cut to its size again (ffs_trim_tail), which packs it into an
 * already broken block where one has room.  A change to a tail therefore needs
 * one free block, even if fragments would hold the result. */
#include "filsys_sys.h"

#include "filsys_ops.h"
#include "check.h"
#include "ffs.h"

/* Cylinder group header fields. */
enum {
    CG_MAGIC_OFF = 4, CG_TIME = 8, CG_CGX = 12, CG_NDBLK = 20, CG_NDIR = 24,
    CG_NBFREE = 28, CG_NIFREE = 32, CG_NFFREE = 36, CG_ROTOR = 40,
    CG_IROTOR = 48, CG_FRSUM = 52, CG_IUSEDOFF = 92, CG_FREEOFF = 96,
    CG_CLUSTERSUMOFF = 104, CG_CLUSTEROFF = 108, CG_NCLUSTERBLKS = 112,
    CG_HDR = 168,
    CG_MAGIC = 0x090255,
};

/* An entry of the summary area, one per group. */
enum { CS_NDIR = 0, CS_NBFREE = 4, CS_NIFREE = 8, CS_NFFREE = 12, CS_SIZE = 16 };

static uint32_t g32(const filsys_edition_t *fs, const uint8_t *p) {
    return fs->desc.bo->get32(p);
}

static void add32(const filsys_edition_t *fs, uint8_t *p, int d) {
    fs->desc.bo->put32(p, fs->desc.bo->get32(p) + (uint32_t)d);
}

static int bit_get(const uint8_t *map, uint32_t i) {
    return map[i / 8] >> (i % 8) & 1;
}

static void bit_put(uint8_t *map, uint32_t i, int v) {
    if (v)
        map[i / 8] |= (uint8_t)(1u << (i % 8));
    else
        map[i / 8] &= (uint8_t)~(1u << (i % 8));
}

static uint64_t cg_byte_off(const filsys_edition_t *fs, uint32_t cg) {
    const ffs_state *f = &fs->ffs;
    return ((filsys_bno_t)cg * f->fpg +
            (filsys_bno_t)f->cgoffset * (cg & ~f->cgmask) + f->cblkno) *
           (uint64_t)f->fsize;
}

/* Read group `cg` into a new buffer and check that its maps lie inside it. */
static int cg_read(filsys_edition_t *fs, uint32_t cg, uint8_t **out) {
    const ffs_state *f = &fs->ffs;
    uint8_t *b = filsys_alloc(FILSYS_AL_BLOCK, f->cgsize, 0);
    if (!b)
        return -ENOMEM;
    int rc = -EIO;
    if (fs->io->read(fs, b, f->cgsize, (off_t)(fs->base + cg_byte_off(fs, cg))) == 0 &&
        g32(fs, b + CG_MAGIC_OFF) == CG_MAGIC && g32(fs, b + CG_CGX) == cg) {
        uint32_t ndblk = g32(fs, b + CG_NDBLK);
        uint32_t iused = g32(fs, b + CG_IUSEDOFF), free = g32(fs, b + CG_FREEOFF);
        uint32_t sum = g32(fs, b + CG_CLUSTERSUMOFF);
        uint32_t clu = g32(fs, b + CG_CLUSTEROFF);
        uint32_t ncl = g32(fs, b + CG_NCLUSTERBLKS);
        if (ndblk <= f->fpg && iused >= CG_HDR &&
            (uint64_t)iused + (f->ipg + 7) / 8 <= f->cgsize && free >= CG_HDR &&
            (uint64_t)free + (f->fpg + 7) / 8 <= f->cgsize &&
            (!f->contigsumsize ||
             (ncl == ndblk / f->frag &&
              (uint64_t)sum + 4 * ((uint64_t)f->contigsumsize + 1) <= f->cgsize &&
              (uint64_t)clu + (ncl + 7) / 8 <= f->cgsize)))
            rc = 0;
    }
    if (rc)
        filsys_free(FILSYS_AL_BLOCK, b, f->cgsize);
    else
        *out = b;
    return rc;
}

/* Write group `cg` back and drop the buffer. */
static int cg_write(filsys_edition_t *fs, uint32_t cg, uint8_t *b) {
    ffs_state *f = &fs->ffs;
    fs->desc.bo->put32(b + CG_TIME, (uint32_t)filsys_now());
    int rc = fs->io->write(fs, b, f->cgsize,
                           (off_t)(fs->base + cg_byte_off(fs, cg))) ? -EIO : 0;
    filsys_free(FILSYS_AL_BLOCK, b, f->cgsize);
    f->dirty = 1;
    return rc;
}

static void cg_drop(filsys_edition_t *fs, uint8_t *b) {
    filsys_free(FILSYS_AL_BLOCK, b, fs->ffs.cgsize);
}

/* Move one count in the group, its summary entry and the totals together. */
static void count(filsys_edition_t *fs, uint32_t cg, uint8_t *b, int cgoff,
                  int csoff, uint32_t *total, int d) {
    add32(fs, b + cgoff, d);
    add32(fs, fs->ffs.cs + cg * CS_SIZE + csoff, d);
    *total += (uint32_t)d;
}

/* The free bits of the block that starts at fragment `i` of the group. */
static uint32_t blk_mask(const filsys_edition_t *fs, const uint8_t *map, uint32_t i) {
    uint32_t m = 0;
    for (uint32_t k = 0; k < fs->ffs.frag; k++)
        m |= (uint32_t)bit_get(map, i + k) << k;
    return m;
}

/* Add (sign 1) or remove (-1) a block with free bits `m` from the counts: a
 * whole free block, or else its free fragments and the runs they make. */
static void account(filsys_edition_t *fs, uint32_t cg, uint8_t *b, uint32_t m,
                    int sign) {
    ffs_state *f = &fs->ffs;
    if (m == (1u << f->frag) - 1) {
        count(fs, cg, b, CG_NBFREE, CS_NBFREE, &f->nbfree, sign);
        return;
    }
    uint32_t run = 0, n = 0;
    for (uint32_t k = 0; k <= f->frag; k++) {
        if (k < f->frag && (m >> k & 1)) {
            run++;
            n++;
        } else if (run) {
            add32(fs, b + CG_FRSUM + 4 * run, sign);
            run = 0;
        }
    }
    count(fs, cg, b, CG_NFFREE, CS_NFFREE, &f->nffree, sign * (int)n);
}

/* Recount the group's runs of free blocks, by length. */
static void cluster_sum(filsys_edition_t *fs, uint8_t *b) {
    uint32_t max = fs->ffs.contigsumsize;
    uint8_t *sum = b + g32(fs, b + CG_CLUSTERSUMOFF);
    const uint8_t *map = b + g32(fs, b + CG_CLUSTEROFF);
    uint32_t ncl = g32(fs, b + CG_NCLUSTERBLKS), run = 0;
    for (uint32_t k = 1; k <= max; k++)
        fs->desc.bo->put32(sum + 4 * k, 0);
    for (uint32_t i = 0; i <= ncl; i++) {
        if (i < ncl && bit_get(map, i)) {
            run++;
        } else if (run) {
            add32(fs, sum + 4 * (run < max ? run : max), 1);
            run = 0;
        }
    }
}

/* Mark fragments [at, at+n) of the group, all in one block, free or used.
 * -EIO if any is already so: the map and the files disagree. */
static int set_frags(filsys_edition_t *fs, uint32_t cg, uint8_t *b, uint32_t at,
                     uint32_t n, int free) {
    ffs_state *f = &fs->ffs;
    uint8_t *map = b + g32(fs, b + CG_FREEOFF);
    uint32_t blk = at - at % f->frag;
    for (uint32_t k = at; k < at + n; k++)
        if (bit_get(map, k) == free)
            return -EIO;
    uint32_t old = blk_mask(fs, map, blk);
    account(fs, cg, b, old, -1);
    for (uint32_t k = at; k < at + n; k++)
        bit_put(map, k, free);
    uint32_t now = blk_mask(fs, map, blk);
    account(fs, cg, b, now, 1);
    if (f->contigsumsize && blk / f->frag < g32(fs, b + CG_NCLUSTERBLKS)) {
        bit_put(b + g32(fs, b + CG_CLUSTEROFF), blk / f->frag,
                now == (1u << f->frag) - 1);
        cluster_sum(fs, b);
    }
    return 0;
}

/* The start, within the group, of a free run of `n` fragments: in the
 * smallest run of a broken block that holds it, else the start of a free
 * block.  -1 if the group has neither. */
static long find_frags(filsys_edition_t *fs, const uint8_t *b, uint32_t n) {
    ffs_state *f = &fs->ffs;
    const uint8_t *map = b + g32(fs, b + CG_FREEOFF);
    uint32_t ndblk = g32(fs, b + CG_NDBLK), all = (1u << f->frag) - 1;
    uint32_t fit = 0;
    for (uint32_t k = n; k < f->frag && !fit; k++)
        if (g32(fs, b + CG_FRSUM + 4 * k))
            fit = k;
    if (!fit && !g32(fs, b + CG_NBFREE))
        return -1;
    uint32_t start = g32(fs, b + CG_ROTOR);
    start = start < ndblk ? start - start % f->frag : 0;
    uint32_t blocks = (ndblk + f->frag - 1) / f->frag;
    for (uint32_t j = 0; j < blocks; j++) {
        uint32_t i = (start / f->frag + j) % blocks * f->frag;
        uint32_t m = blk_mask(fs, map, i);
        if (!fit) {
            if (m == all)
                return (long)i;
        } else if (m != all) {
            uint32_t run = 0;
            for (uint32_t k = 0; k <= f->frag; k++) {
                if (k < f->frag && (m >> k & 1)) {
                    run++;
                } else {
                    if (run == fit)
                        return (long)(i + k - run);
                    run = 0;
                }
            }
        }
    }
    return -1;
}

/* Allocate `n` fragments (n = frag: a block) anywhere, starting the search at
 * the group last used; with `packed`, only out of a broken block. */
static int alloc_frags(filsys_edition_t *fs, uint32_t n, int packed,
                       filsys_bno_t *out) {
    ffs_state *f = &fs->ffs;
    for (uint32_t j = 0; j < f->ncg; j++) {
        uint32_t cg = (f->rotor + j) % f->ncg;
        const uint8_t *cs = f->cs + cg * CS_SIZE;
        int frags = n < f->frag && g32(fs, cs + CS_NFFREE);
        if (!frags && (packed || !g32(fs, cs + CS_NBFREE)))
            continue;
        uint8_t *b;
        int rc = cg_read(fs, cg, &b);
        if (rc)
            return rc;
        long at = find_frags(fs, b, n);
        if (at < 0 || (packed && blk_mask(fs, b + g32(fs, b + CG_FREEOFF),
                                          (uint32_t)at - (uint32_t)at % f->frag) ==
                                 (1u << f->frag) - 1)) {
            cg_drop(fs, b);
            continue;
        }
        rc = set_frags(fs, cg, b, (uint32_t)at, n, 0);
        if (rc) {
            cg_drop(fs, b);
            return rc;
        }
        fs->desc.bo->put32(b + CG_ROTOR, (uint32_t)at);
        f->rotor = cg;
        *out = (filsys_bno_t)cg * f->fpg + (uint32_t)at;
        return cg_write(fs, cg, b);
    }
    return -ENOSPC;
}

static int free_frags(filsys_edition_t *fs, filsys_bno_t bno, uint32_t n) {
    ffs_state *f = &fs->ffs;
    if (bno == 0 || bno >= fs->fsize || n == 0 || n > f->frag ||
        filsys_mod(bno, f->frag) + n > f->frag || n > fs->fsize - bno)
        return -EIO;
    uint32_t cg = (uint32_t)filsys_div(bno, f->fpg);
    uint8_t *b;
    int rc = cg_read(fs, cg, &b);
    if (rc)
        return rc;
    rc = set_frags(fs, cg, b, filsys_mod(bno, f->fpg), n, 1);
    if (rc) {
        cg_drop(fs, b);
        return rc;
    }
    return cg_write(fs, cg, b);
}

/* A zeroed block, as the shared block-map code expects. */
static int ffs_balloc(filsys_edition_t *fs, filsys_bno_t *bno) {
    int rc = alloc_frags(fs, fs->ffs.frag, 0, bno);
    if (rc)
        return rc;
    size_t n = fs->desc.bsize;
    uint8_t *z = filsys_alloc(FILSYS_AL_BLOCK, n, 1);
    if (!z)
        rc = -ENOMEM;
    else if (fs->desc.ops->write_block(fs, *bno, z))
        rc = -EIO;
    if (z)
        filsys_free(FILSYS_AL_BLOCK, z, n);
    if (rc)
        (void)free_frags(fs, *bno, fs->ffs.frag);
    return rc;
}

static int ffs_bfree(filsys_edition_t *fs, filsys_bno_t bno) {
    return free_frags(fs, bno, fs->ffs.frag);
}

/* ---- the fragment tail --------------------------------------------------- */

/* The logical block holding byte size-1. */
static filsys_bno_t tail_lbn(const filsys_edition_t *fs, uint64_t size) {
    return size ? filsys_div(size - 1, fs->desc.bsize) : 0;
}

uint32_t ffs_nfrags(const filsys_edition_t *fs, filsys_bno_t lbn, uint64_t size) {
    uint64_t start = (uint64_t)lbn * fs->desc.bsize;
    if (lbn >= (filsys_bno_t)fs->desc.ndaddr || size >= start + fs->desc.bsize)
        return fs->ffs.frag;
    return size > start
        ? (uint32_t)filsys_div(size - start + fs->ffs.fsize - 1, fs->ffs.fsize) : 0;
}

/* Make the tail of `ip` (its size still the old one) a whole block, in place
 * if the rest of its block is free, else by moving it.  The inode is written
 * before the old fragments are freed. */
int ffs_widen_tail(filsys_edition_t *fs, filsys_inode_t *ip) {
    ffs_state *f = &fs->ffs;
    filsys_bno_t lbn = tail_lbn(fs, ip->size);
    if (!ip->size || lbn >= (filsys_bno_t)fs->desc.ndaddr || !ip->addr[lbn])
        return 0;
    uint32_t n = ffs_nfrags(fs, lbn, ip->size);
    if (n == f->frag)
        return 0;
    filsys_bno_t old = ip->addr[lbn], to;
    size_t have = (size_t)n * f->fsize, bsize = fs->desc.bsize;
    uint8_t *buf = filsys_alloc(FILSYS_AL_BLOCK, bsize, 1);
    if (!buf)
        return -ENOMEM;
    int rc = old >= fs->fsize || n > fs->fsize - old ||
             fs->io->read(fs, buf, have, (off_t)(fs->base + old * f->fsize)) ? -EIO : 0;

    int in_place = 0;
    if (!rc && filsys_mod(old, f->frag) == 0 && f->frag <= fs->fsize - old) {
        uint32_t cg = (uint32_t)filsys_div(old, f->fpg);
        uint8_t *b;
        rc = cg_read(fs, cg, &b);
        if (!rc) {
            if (set_frags(fs, cg, b, filsys_mod(old, f->fpg) + n, f->frag - n, 0) == 0) {
                in_place = 1;
                rc = cg_write(fs, cg, b);
            } else {
                cg_drop(fs, b);
            }
        }
    }
    if (!rc && in_place) {
        /* the new fragments may hold another file's old bytes */
        if (fs->io->write(fs, buf + have, bsize - have,
                          (off_t)(fs->base + old * f->fsize + have)))
            rc = -EIO;
    } else if (!rc) {
        rc = alloc_frags(fs, f->frag, 0, &to);
        if (!rc && fs->desc.ops->write_block(fs, to, buf))
            rc = -EIO;
        if (!rc) {
            ip->addr[lbn] = to;
            rc = fs->desc.ops->inode->write_inode(fs, ip->ino, ip);
        }
        if (!rc)
            rc = free_frags(fs, old, n);
    }
    filsys_free(FILSYS_AL_BLOCK, buf, bsize);
    return rc;
}

/* Move a tail of `n` fragments held in a whole block into a broken block with
 * room for it, freeing the block; -ENOSPC if there is none.  The inode is
 * written before the old block is freed. */
static int pack_tail(filsys_edition_t *fs, filsys_inode_t *ip, filsys_bno_t lbn,
                     uint32_t n) {
    ffs_state *f = &fs->ffs;
    filsys_bno_t old = ip->addr[lbn], to;
    size_t len = (size_t)n * f->fsize, bsize = fs->desc.bsize;
    if (old >= fs->fsize || n > fs->fsize - old)
        return -EIO;
    int rc = alloc_frags(fs, n, 1, &to);
    if (rc)
        return rc;
    uint8_t *buf = filsys_alloc(FILSYS_AL_BLOCK, bsize, 0);
    if (!buf)
        rc = -ENOMEM;
    else if (fs->io->read(fs, buf, len, (off_t)(fs->base + old * f->fsize)) ||
             fs->io->write(fs, buf, len, (off_t)(fs->base + to * f->fsize)))
        rc = -EIO;
    if (buf)
        filsys_free(FILSYS_AL_BLOCK, buf, bsize);
    if (!rc) {
        ip->addr[lbn] = to;
        rc = fs->desc.ops->inode->write_inode(fs, ip->ino, ip);
        if (rc)
            ip->addr[lbn] = old;
    }
    if (rc) {
        (void)free_frags(fs, to, n);
        return rc;
    }
    return free_frags(fs, old, f->frag);
}

/* Cut the block that is now the tail of `ip` from what it held when the size
 * was `held` to what the size needs.  `held` of UINT64_MAX means a whole
 * block, which the caller has made sure of. */
int ffs_trim_tail(filsys_edition_t *fs, filsys_inode_t *ip, uint64_t held) {
    filsys_bno_t lbn = tail_lbn(fs, ip->size);
    if (lbn >= (filsys_bno_t)fs->desc.ndaddr || !ip->addr[lbn])
        return 0;
    uint32_t have = ffs_nfrags(fs, lbn, held), want = ffs_nfrags(fs, lbn, ip->size);
    if (have <= want)
        return 0;
    if (want && have == fs->ffs.frag) {
        int rc = pack_tail(fs, ip, lbn, want);
        if (rc != -ENOSPC)
            return rc;
    }
    int rc = free_frags(fs, ip->addr[lbn] + want, have - want);
    if (!rc && !want)
        ip->addr[lbn] = 0;
    return rc;
}

/* Before the shared code frees blocks [first, ...) as whole blocks: a tail of
 * fragments among them is freed here, as the fragments it is. */
int ffs_drop_tail(filsys_edition_t *fs, filsys_inode_t *ip, filsys_bno_t first) {
    filsys_bno_t lbn = tail_lbn(fs, ip->size);
    if (!ip->size || lbn < first || lbn >= (filsys_bno_t)fs->desc.ndaddr ||
        !ip->addr[lbn])
        return 0;
    uint32_t n = ffs_nfrags(fs, lbn, ip->size);
    if (n == fs->ffs.frag)
        return 0;
    int rc = free_frags(fs, ip->addr[lbn], n);
    if (!rc)
        ip->addr[lbn] = 0;
    return rc;
}

/* ---- inodes -------------------------------------------------------------- */

static int ffs_ialloc(filsys_edition_t *fs, uint32_t *ino) {
    ffs_state *f = &fs->ffs;
    for (uint32_t j = 0; j < f->ncg; j++) {
        uint32_t cg = (f->irotor + j) % f->ncg;
        if (!g32(fs, f->cs + cg * CS_SIZE + CS_NIFREE))
            continue;
        uint8_t *b;
        int rc = cg_read(fs, cg, &b);
        if (rc)
            return rc;
        uint8_t *map = b + g32(fs, b + CG_IUSEDOFF);
        for (uint32_t i = 0; i < f->ipg; i++) {
            /* inodes 0 and 1 are never handed out, 2 is the root */
            if ((cg == 0 && i <= FFS_ROOTINO) || bit_get(map, i))
                continue;
            bit_put(map, i, 1);
            count(fs, cg, b, CG_NIFREE, CS_NIFREE, &f->nifree, -1);
            fs->desc.bo->put32(b + CG_IROTOR, i);
            rc = cg_write(fs, cg, b);
            if (rc)
                return rc;
            f->irotor = cg;
            *ino = cg * f->ipg + i;
            return ffs_clear_inode(fs, *ino);
        }
        cg_drop(fs, b);
    }
    return -ENOSPC;
}

static void ffs_ifree(filsys_edition_t *fs, uint32_t ino) {
    ffs_state *f = &fs->ffs;
    if (ino <= FFS_ROOTINO || ino > fs->maxino)
        return;
    uint32_t cg = ino / f->ipg, i = ino % f->ipg;
    uint8_t *b;
    if (cg_read(fs, cg, &b))
        return;   /* left marked used: fsck finds it */
    uint8_t *map = b + g32(fs, b + CG_IUSEDOFF);
    if (!bit_get(map, i)) {
        cg_drop(fs, b);
        return;
    }
    bit_put(map, i, 0);
    count(fs, cg, b, CG_NIFREE, CS_NIFREE, &f->nifree, 1);
    (void)cg_write(fs, cg, b);
}

/* One directory more or fewer in the group of `ino`. */
int ffs_count_dir(filsys_edition_t *fs, uint32_t ino, int d) {
    uint32_t cg = ino / fs->ffs.ipg;
    uint8_t *b;
    int rc = cg_read(fs, cg, &b);
    if (rc)
        return rc;
    count(fs, cg, b, CG_NDIR, CS_NDIR, &fs->ffs.ndir, d);
    return cg_write(fs, cg, b);
}

const alloc_ops_t ffs_alloc_ops = {
    .balloc = ffs_balloc,
    .bfree  = ffs_bfree,
    .ialloc = ffs_ialloc,
    .ifree  = ffs_ifree,
    .sync   = ffs_flush,
};
