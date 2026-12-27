/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* alloc_ffs.c - Fast File System allocation: blocks, fragments and inodes in
 * the 4.4BSD and 4.2BSD forms of cylinder group, with their summaries,
 * cluster maps and rotational tables, and the fragment tail of a small file.
 *
 * Only the last block of a file of no more than the direct blocks may be a
 * run of fragments.  The shared write and truncate code deals in whole blocks,
 * so before changing a file's tail it is widened to a block (ffs_widen_tail)
 * and afterwards cut to its size again (ffs_trim_tail), which packs it into an
 * already broken block where one has room.  Where there is no free block to
 * widen into, a tail that stays within its block takes just the fragments it
 * needs (ffs_grow_tail). */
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
    CG_NCYL = 16, CG_NIBLK = 18, CG_BTOTOFF = 84, CG_BOFF = 88,
    CG_NEXTFREEOFF = 100, CG_FFS2_NIBLK = 116, CG_INITEDIBLK = 120, CG_FFS2_TIME = 136, CG_CKHASH = 132, DI2_CKHASH_AT = 244,
    CG_HDR = 168,
    SB_OLD_NCYL = 176, SB_OLD_CPG = 180, SB_OLD_NRPOS = 1360,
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

/* Where the group's inode map and free map start. */
static uint32_t inomap_off(const filsys_edition_t *fs, const uint8_t *b) {
    return fs->ffs.oldcg ? (uint32_t)OCG_IUSED : g32(fs, b + CG_IUSEDOFF);
}

static uint32_t freemap_off(const filsys_edition_t *fs, const uint8_t *b) {
    return fs->ffs.oldcg ? (uint32_t)OCG_FREE : g32(fs, b + CG_FREEOFF);
}

/* One free block more or fewer, at fragment `blk` of a 4.2BSD group, in its
 * tables by cylinder and rotational position (the superblock was checked to
 * keep the cylinder in range). */
static void rot_count(const filsys_edition_t *fs, uint8_t *b, uint32_t blk,
                      int d) {
    const ffs_state *f = &fs->ffs;
    uint64_t s = (uint64_t)blk * f->nspf, in = s % f->spc;
    uint32_t cyl = (uint32_t)(s / f->spc);
    uint64_t at = in % f->nsect, per = f->nsect;
    if (f->interleave && f->npsect >= f->nsect) {   /* 4.3BSD's skews */
        at = (in / f->nsect * f->trackskew + at * f->interleave) % f->nsect;
        per = f->npsect;
    }
    uint8_t *n = b + OCG_B + (cyl * OCG_NRPOS + at * OCG_NRPOS / per) * 2;
    add32(fs, b + OCG_BTOT + 4 * cyl, d);
    fs->desc.bo->put16(n, (uint16_t)(fs->desc.bo->get16(n) + d));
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
        g32(fs, b + (f->oldcg ? OCG_MAGIC_OFF : CG_MAGIC_OFF)) == CG_MAGIC &&
        g32(fs, b + CG_CGX) == cg) {
        uint32_t ndblk = g32(fs, b + CG_NDBLK);
        /* the superblock's check keeps a 4.2BSD group's fixed maps inside */
        uint32_t iused = inomap_off(fs, b), free = freemap_off(fs, b);
        uint32_t sum = g32(fs, b + CG_CLUSTERSUMOFF);
        uint32_t clu = g32(fs, b + CG_CLUSTEROFF);
        uint32_t ncl = g32(fs, b + CG_NCLUSTERBLKS);
        if (f->oldcg)
            rc = ndblk <= f->fpg ? 0 : -EIO;
        else if (ndblk <= f->fpg && iused >= CG_HDR &&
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

/* The old layout's tables of free blocks by cylinder, where a group is one
 * cylinder with one rotational position: the group's count of free blocks.
 * NetBSD's fsck compares them on a volume without the updated-flags bit. */
static void old_tables(const filsys_edition_t *fs, uint8_t *b, uint32_t nbfree) {
    const ffs_state *f = &fs->ffs;
    const byte_order_ops_t *bo = fs->desc.bo;
    uint32_t btot = g32(fs, b + CG_BTOTOFF), boff = g32(fs, b + CG_BOFF);
    if (!f->oldcg && !f->ufs2 && btot == CG_HDR && boff == CG_HDR + 4 &&
        inomap_off(fs, b) == CG_HDR + 6) {
        bo->put32(b + btot, nbfree);
        bo->put16(b + boff, (uint16_t)nbfree);
    }
}

/* Write group `cg` back and drop the buffer. */
static int cg_write(filsys_edition_t *fs, uint32_t cg, uint8_t *b) {
    ffs_state *f = &fs->ffs;
    old_tables(fs, b, g32(fs, b + CG_NBFREE));
    if (f->ufs2) {   /* UFS2 keeps the time in 64 bits, later in the header */
        uint64_t now = filsys_now();
        fs->desc.bo->put32(b + CG_FFS2_TIME, fs->desc.bo == &bo_be ? (uint32_t)(now >> 32) : (uint32_t)now);
        fs->desc.bo->put32(b + CG_FFS2_TIME + 4, fs->desc.bo == &bo_be ? (uint32_t)now : (uint32_t)(now >> 32));
    } else {
        fs->desc.bo->put32(b + CG_TIME, (uint32_t)filsys_now());
    }
    if (ffs_ckhash_kept(fs) & 2) {   /* CK_CYLGRP: FreeBSD's hash over the group */
        fs->desc.bo->put32(b + CG_CKHASH, 0);
        fs->desc.bo->put32(b + CG_CKHASH, ffs_crc32c(~(uint32_t)0, b, f->cgsize));
    }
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
                  int csoff, uint64_t *total, int d) {
    add32(fs, b + cgoff, d);
    add32(fs, fs->ffs.cs + cg * CS_SIZE + csoff, d);
    *total += (uint64_t)(int64_t)d;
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
    uint8_t *map = b + freemap_off(fs, b);
    uint32_t blk = at - at % f->frag;
    for (uint32_t k = at; k < at + n; k++)
        if (bit_get(map, k) == free)
            return -EIO;
    uint32_t old = blk_mask(fs, map, blk);
    account(fs, cg, b, old, -1);
    for (uint32_t k = at; k < at + n; k++)
        bit_put(map, k, free);
    uint32_t now = blk_mask(fs, map, blk), all = (1u << f->frag) - 1;
    account(fs, cg, b, now, 1);
    if (f->oldcg && (old == all) != (now == all))
        rot_count(fs, b, blk, now == all ? 1 : -1);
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
    const uint8_t *map = b + freemap_off(fs, b);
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
        if (at < 0 || (packed && blk_mask(fs, b + freemap_off(fs, b),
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

/* Widening takes a whole block; a volume without one may still have the
 * fragments a longer tail needs, after it or elsewhere. */
int ffs_grow_tail(filsys_edition_t *fs, filsys_inode_t *ip, uint64_t size) {
    ffs_state *f = &fs->ffs;
    filsys_bno_t lbn = tail_lbn(fs, ip->size);
    if (!ip->size || size <= ip->size || tail_lbn(fs, size) != lbn ||
        lbn >= (filsys_bno_t)fs->desc.ndaddr || !ip->addr[lbn])
        return -ENOSPC;
    uint32_t have = ffs_nfrags(fs, lbn, ip->size), want = ffs_nfrags(fs, lbn, size);
    filsys_bno_t old = ip->addr[lbn], to = old;
    if (old >= fs->fsize || have > fs->fsize - old ||
        filsys_mod(old, f->frag) + have > f->frag)
        return -EIO;

    int in_place = want <= have, rc = 0;
    if (!in_place && filsys_mod(old, f->frag) + want <= f->frag &&
        want <= fs->fsize - old) {
        uint32_t cg = (uint32_t)filsys_div(old, f->fpg);
        uint8_t *b;
        rc = cg_read(fs, cg, &b);
        if (rc)
            return rc;
        if (set_frags(fs, cg, b, filsys_mod(old, f->fpg) + have, want - have, 0) == 0) {
            in_place = 1;
            rc = cg_write(fs, cg, b);
            if (rc)
                return rc;
        } else {
            cg_drop(fs, b);
        }
    }
    if (!in_place) {
        rc = alloc_frags(fs, want, 0, &to);
        if (rc)
            return rc;
    }

    /* what the tail held, then zeros to the end of its new fragments */
    size_t keep = (size_t)(ip->size - (uint64_t)lbn * fs->desc.bsize);
    size_t len = (size_t)want * f->fsize, bsize = fs->desc.bsize;
    uint8_t *buf = filsys_alloc(FILSYS_AL_BLOCK, bsize, 1);
    if (!buf)
        rc = -ENOMEM;
    else if (fs->io->read(fs, buf, keep, (off_t)(fs->base + old * f->fsize)) ||
             fs->io->write(fs, buf, len, (off_t)(fs->base + to * f->fsize)))
        rc = -EIO;
    if (buf)
        filsys_free(FILSYS_AL_BLOCK, buf, bsize);

    uint64_t was = ip->size;
    if (!rc) {
        ip->addr[lbn] = to;
        ip->size = size;
        rc = fs->desc.ops->inode->write_inode(fs, ip->ino, ip);
        if (rc) {
            ip->addr[lbn] = old;
            ip->size = was;
        }
    }
    /* the fragments no longer named: the old ones, or the new on failure */
    if (rc && to != old)
        (void)free_frags(fs, to, want);
    else if (!rc && to != old)
        rc = free_frags(fs, old, have);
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
int ffs_free_run(filsys_edition_t *fs, filsys_bno_t bno, uint32_t n) {
    return free_frags(fs, bno, n);
}

int ffs_trim_tail(filsys_edition_t *fs, filsys_inode_t *ip, uint64_t held,
                  filsys_blklist_t *later) {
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
    int rc = later ? filsys_blklist_run(later, ip->addr[lbn] + want, have - want,
                                        !want)
                   : free_frags(fs, ip->addr[lbn] + want, have - want);
    if (!rc && !want)
        ip->addr[lbn] = 0;
    return rc;
}

/* Before the shared code frees blocks [first, ...) as whole blocks: a tail of
 * fragments among them is queued here, as the fragments it is. */
int ffs_drop_tail(filsys_edition_t *fs, filsys_inode_t *ip, filsys_bno_t first,
                  filsys_blklist_t *later) {
    filsys_bno_t lbn = tail_lbn(fs, ip->size);
    if (!ip->size || lbn < first || lbn >= (filsys_bno_t)fs->desc.ndaddr ||
        !ip->addr[lbn])
        return 0;
    uint32_t n = ffs_nfrags(fs, lbn, ip->size);
    if (n == fs->ffs.frag)
        return 0;
    int rc = filsys_blklist_run(later, ip->addr[lbn], n, 1);
    if (!rc)
        ip->addr[lbn] = 0;
    return rc;
}

/* ---- inodes -------------------------------------------------------------- */

static filsys_bno_t cg_start(const filsys_edition_t *fs, uint32_t cg);

/* Zero the inode blocks of group `cg` up to the one holding inode `i`, and move
 * the group's mark of the inodes in use past them. */
static int init_inodes(filsys_edition_t *fs, uint32_t cg, uint8_t *b, uint32_t i) {
    const ffs_state *f = &fs->ffs;
    uint32_t from = g32(fs, b + CG_INITEDIBLK) / f->inopb;
    uint32_t to = i / f->inopb + 1;
    uint8_t *blk = filsys_alloc(FILSYS_AL_BLOCK, fs->desc.bsize, 1);
    if (!blk)
        return -ENOMEM;
    filsys_bno_t at = cg_start(fs, cg) + f->iblkno;
    int rc = 0;
    for (uint32_t k = from; k < to && !rc; k++)
        rc = fs->io->write(fs, blk, fs->desc.bsize,
                           (off_t)(fs->base + (at + (filsys_bno_t)k * f->frag) * f->fsize))
                 ? -EIO : 0;
    filsys_free(FILSYS_AL_BLOCK, blk, fs->desc.bsize);
    if (!rc)
        fs->desc.bo->put32(b + CG_INITEDIBLK, to * f->inopb);
    return rc;
}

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
        uint8_t *map = b + inomap_off(fs, b);
        for (uint32_t i = 0; i < f->ipg; i++) {
            /* inodes 0 and 1 are never handed out, 2 is the root */
            if ((cg == 0 && i <= FFS_ROOTINO) || bit_get(map, i))
                continue;
            /* UFS2 formats a group's inodes as they are needed: those past
             * the group's mark hold whatever was there.  Take in the blocks up
             * to this one, as zeros, before it is handed out. */
            if (f->ufs2 && i >= g32(fs, b + CG_INITEDIBLK)) {
                rc = init_inodes(fs, cg, b, i);
                if (rc) {
                    cg_drop(fs, b);
                    return rc;
                }
            }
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
    uint8_t *map = b + inomap_off(fs, b);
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

/* ---- checking ------------------------------------------------------------ */

/* The group's first fragment of metadata (its copy of the superblock). */
static filsys_bno_t cg_start(const filsys_edition_t *fs, uint32_t cg) {
    const ffs_state *f = &fs->ffs;
    return (filsys_bno_t)cg * f->fpg + (filsys_bno_t)f->cgoffset * (cg & ~f->cgmask);
}

static uint32_t cg_ndblk(const filsys_edition_t *fs, uint32_t cg) {
    filsys_bno_t left = fs->fsize - (filsys_bno_t)cg * fs->ffs.fpg;
    return left < fs->ffs.fpg ? (uint32_t)left : fs->ffs.fpg;
}

uint32_t ffs_block_units(filsys_edition_t *fs, const filsys_inode_t *ip,
                         filsys_bno_t lbn) {
    if (!ip)
        return fs->ffs.frag;
    uint32_t n = ffs_nfrags(fs, lbn, ip->size);
    return n ? n : fs->ffs.frag;   /* a block past the end: all of it */
}

static void claim(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_bno_t from,
                  filsys_bno_t to) {
    for (filsys_bno_t i = from; i < to && i < fs->fsize; i++)
        cx->bmap[i >> 3] |= (uint8_t)(1u << (i & 7));
}

/* Solaris's log (illumos ufs_log.h, lufs_alloc and lufs_free): a block
 * holding an extent_block_t, and the runs of sectors its extents name.  The
 * block says LUFS_EXTENTS, type 0, so its checksum (setsum: the sum of its
 * words, the checksum's own as zero) is what tells it from anything else.
 * One that is not counts for nothing, and its blocks then show as missing. */
static void claim_sunlog(filsys_edition_t *fs, filsys_chkctx_t *cx) {
    const ffs_state *f = &fs->ffs;
    uint32_t (*get32)(const uint8_t *) = fs->desc.bo->get32;
    uint32_t bsize = fs->desc.bsize;
    if (!f->sunlog || f->sunlog >= fs->fsize)
        return;
    uint8_t *b = filsys_alloc(FILSYS_AL_BLOCK, bsize, 0);
    if (!b)
        return;
    int good = !fs->desc.ops->read_block(fs, f->sunlog, b) && get32(b) == 0 &&
               get32(b + 8) <= (bsize - 20) / 12;
    if (good) {
        uint32_t sum = 0;
        for (uint32_t i = 0; i < bsize; i += 4)
            sum += i == 4 ? 0 : get32(b + i);
        good = sum == get32(b + 4);
    }
    if (good) {
        claim(fs, cx, f->sunlog, f->sunlog + f->frag);
        for (uint32_t i = 0, n = get32(b + 8); i < n; i++) {
            const uint8_t *e = b + 20 + 12 * (size_t)i;   /* lbno, pbno, nbno */
            filsys_bno_t at = get32(e + 4) >> f->fsbtodb;
            claim(fs, cx, at, at + (get32(e + 8) >> f->fsbtodb));
        }
    } else {
        if (!fs->quiet) printf("note: the Solaris log's block of extents is not one: the log's "
               "blocks are not counted\n");
    }
    filsys_free(FILSYS_AL_BLOCK, b, bsize);
}

/* Each group's superblock copy, header and inodes (in the first group also
 * the boot area before them), the summary area, and Solaris's log. */
void ffs_claim_meta(filsys_edition_t *fs, filsys_chkctx_t *cx) {
    const ffs_state *f = &fs->ffs;
    for (uint32_t cg = 0; cg < f->ncg; cg++) {
        filsys_bno_t start = cg_start(fs, cg);
        claim(fs, cx, cg ? start + f->sblkno : 0, start + f->dblkno);
    }
    claim(fs, cx, f->csaddr, (filsys_bno_t)f->csaddr + f->cssize / f->fsize);
    claim_sunlog(fs, cx);
}

/* The inode map and directory count of group `cg`, from the inodes. */
static int cg_inodes(filsys_edition_t *fs, uint32_t cg, uint8_t *used,
                     uint32_t *ndir) {
    const ffs_state *f = &fs->ffs;
    uint8_t *blk = filsys_alloc(FILSYS_AL_BLOCK, fs->desc.bsize, 0);
    if (!blk)
        return -ENOMEM;
    filsys_bno_t at = cg_start(fs, cg) + f->iblkno;
    int rc = 0;
    *ndir = 0;
    memset(used, 0, (f->ipg + 7) / 8);
    /* UFS2 does not set up all of a group's inodes at once: the ones past
     * the group's mark hold whatever was there, and are free. */
    uint32_t lim = f->ipg;
    uint8_t *h;
    if (f->ufs2 && cg_read(fs, cg, &h) == 0) {
        uint32_t init = g32(fs, h + CG_INITEDIBLK);
        lim = init < f->ipg ? init : f->ipg;
        cg_drop(fs, h);
    }
    for (uint32_t i = 0; i < f->ipg && !rc; i++) {
        uint32_t mode = 0;
        if (i < lim) {
            if (i % f->inopb == 0)
                rc = fs->desc.ops->read_block(fs, at + i / f->inopb * f->frag, blk)
                         ? -EIO : 0;
            if (rc)
                break;
            mode = fs->desc.bo->get16(blk + i % f->inopb * fs->desc.inode_size);
        }
        if (mode || (cg == 0 && i < FFS_ROOTINO))
            bit_put(used, i, 1);
        if ((mode & fs->desc.ifmt) == fs->desc.ifdir)
            ++*ndir;
    }
    filsys_free(FILSYS_AL_BLOCK, blk, fs->desc.bsize);
    return rc;
}

/* Work out the group's counts, fragment runs, cluster map and inode map from
 * its free map and its inodes. */
static void recount(filsys_edition_t *fs, uint8_t *b, const uint8_t *iused,
                    uint32_t ndir) {
    const ffs_state *f = &fs->ffs;
    const byte_order_ops_t *bo = fs->desc.bo;
    const uint8_t *map = b + freemap_off(fs, b);
    uint32_t ndblk = g32(fs, b + CG_NDBLK), all = (1u << f->frag) - 1;
    uint32_t nbfree = 0, nffree = 0, nifree = 0;
    memset(b + CG_FRSUM, 0, 32);
    if (f->oldcg)
        memset(b + OCG_BTOT, 0, OCG_IUSED - OCG_BTOT);
    for (uint32_t i = 0; i < ndblk; i += f->frag) {
        uint32_t m = 0, run = 0;
        for (uint32_t k = 0; k < f->frag && i + k < ndblk; k++)
            m |= (uint32_t)bit_get(map, i + k) << k;
        if (f->contigsumsize && i / f->frag < g32(fs, b + CG_NCLUSTERBLKS))
            bit_put(b + g32(fs, b + CG_CLUSTEROFF), i / f->frag, m == all);
        if (m == all) {
            nbfree++;
            if (f->oldcg)
                rot_count(fs, b, i, 1);
            continue;
        }
        for (uint32_t k = 0; k <= f->frag; k++) {
            if (k < f->frag && (m >> k & 1)) {
                run++;
                nffree++;
            } else if (run) {
                add32(fs, b + CG_FRSUM + 4 * run, 1);
                run = 0;
            }
        }
    }
    if (f->contigsumsize)
        cluster_sum(fs, b);
    uint8_t *imap = b + inomap_off(fs, b);
    for (uint32_t i = 0; i < f->ipg; i++) {
        bit_put(imap, i, bit_get(iused, i));
        nifree += !bit_get(iused, i);
    }
    old_tables(fs, b, nbfree);
    bo->put32(b + CG_NDIR, ndir);
    bo->put32(b + CG_NBFREE, nbfree);
    bo->put32(b + CG_NIFREE, nifree);
    bo->put32(b + CG_NFFREE, nffree);
}

/* di_blocks of every inode in use against what it holds; `fix` rewrites the
 * wrong ones.  Returns how many were wrong. */
static uint32_t di_blocks(filsys_edition_t *fs, uint32_t cg, const uint8_t *used,
                          int fix) {
    const struct filsys_inode_ops *io = fs->desc.ops->inode;
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < fs->ffs.ipg; i++) {
        uint32_t ino = cg * fs->ffs.ipg + i;
        uint64_t want = 0, have = 0;
        filsys_inode_t ip;
        if (!bit_get(used, i) || ino < FFS_ROOTINO ||
            io->read_inode(fs, ino, &ip) || !ip.mode ||
            io->inode_state(fs, ino, ip.mode) == FILSYS_IN_UNKNOWN ||
            ffs_sectors(fs, &ip, &want) || io->allocated_blocks(fs, &ip, &have) ||
            want == have)
            continue;
        wrong++;
        if (fix)
            (void)io->write_inode(fs, ino, &ip);
        else
            if (!fs->quiet) printf("inode %u block count %llu should be %llu\n", ino,
                   (unsigned long long)have, (unsigned long long)want);
    }
    return wrong;
}

/* Say what in group `cg` does not follow from its free map and inodes. */
static void check_group(filsys_edition_t *fs, uint32_t cg, const uint8_t *b,
                        const uint8_t *iused, uint32_t ndir, filsys_check_t *rep) {
    const ffs_state *f = &fs->ffs;
    uint8_t *c = filsys_alloc(FILSYS_AL_BLOCK, f->cgsize, 0);
    if (!c) {
        if (!fs->quiet) printf("cylinder group %u: out of memory\n", cg);
        rep->errors++;
        return;
    }
    memcpy(c, b, f->cgsize);
    recount(fs, c, iused, ndir);
    const struct { const char *what; uint32_t at, len; } part[] = {
        { "counts", CG_NDIR, 16 },
        { "fragment run counts", CG_FRSUM, 32 },
        { "inode map", inomap_off(fs, b), (f->ipg + 7) / 8 },
        { "cluster map", f->contigsumsize ? g32(fs, b + CG_CLUSTEROFF) : 0,
          f->contigsumsize ? (g32(fs, b + CG_NCLUSTERBLKS) + 7) / 8 : 0 },
        { "cluster summary",
          f->contigsumsize ? g32(fs, b + CG_CLUSTERSUMOFF) : 0,
          f->contigsumsize ? 4 * (f->contigsumsize + 1) : 0 },
        { "rotational tables", OCG_BTOT, f->oldcg ? OCG_IUSED - OCG_BTOT : 0 },
    };
    for (size_t i = 0; i < sizeof part / sizeof part[0]; i++)
        if (memcmp(b + part[i].at, c + part[i].at, part[i].len)) {
            if (!fs->quiet) printf("cylinder group %u: %s wrong\n", cg, part[i].what);
            rep->errors++;
        }
    if (f->ufs2 && (g32(fs, b + CG_INITEDIBLK) > f->ipg ||
                    g32(fs, b + CG_INITEDIBLK) % f->inopb)) {
        if (!fs->quiet) printf("cylinder group %u: initialized inode count wrong\n", cg);
        rep->errors++;
    }
    const uint8_t *cs = f->cs + cg * CS_SIZE;
    for (uint32_t i = 0; i < 4; i++)
        if (g32(fs, cs + 4 * i) != g32(fs, c + CG_NDIR + 4 * i)) {
            if (!fs->quiet) printf("cylinder group %u: summary area entry wrong\n", cg);
            rep->errors++;
            break;
        }
    filsys_free(FILSYS_AL_BLOCK, c, f->cgsize);
}

/* FreeBSD's check hashes of the groups and of the inodes in use.  A group that
 * cannot be read at all is the free-space walk's to report. */
void ffs_verify_cg_hashes(filsys_edition_t *fs, filsys_check_t *rep, int mode,
                          filsys_ask_t *ask) {
    const ffs_state *f = &fs->ffs;
    const byte_order_ops_t *bo = fs->desc.bo;
    uint32_t kept = ffs_ckhash_kept(fs);
    if (!(kept & (CK_CYLGRP | CK_INODE)))
        return;
    uint8_t *blk = filsys_alloc(FILSYS_AL_BLOCK, fs->desc.bsize, 0);
    if (!blk) {
        if (!fs->quiet) printf("check hashes not verified: out of memory\n");
        rep->errors++;
        return;
    }
    for (uint32_t cg = 0; cg < f->ncg; cg++) {
        uint8_t *b;
        if (cg_read(fs, cg, &b))
            continue;
        uint32_t init = g32(fs, b + CG_INITEDIBLK);
        uint32_t lim = init < f->ipg ? init : f->ipg;
        int mend = 0;
        if (kept & CK_CYLGRP) {
            uint32_t was = g32(fs, b + CG_CKHASH);
            bo->put32(b + CG_CKHASH, 0);
            uint32_t want = ffs_crc32c(~(uint32_t)0, b, f->cgsize);
            bo->put32(b + CG_CKHASH, was);
            if (was != want) {
                if (!fs->quiet) printf("cylinder group %u: check hash wrong\n", cg);
                rep->errors++;
                mend = ffs_may_mend(fs, mode, ask, "rewrite cylinder group %u", cg);
            }
        }
        if (!mend)
            cg_drop(fs, b);
        else if (cg_write(fs, cg, b)) {
            if (!fs->quiet) printf("cylinder group %u: cannot write it\n", cg);
            rep->errors++;
        }
        for (uint32_t i = 0; (kept & CK_INODE) && i < lim; i += f->inopb) {
            filsys_bno_t at = cg_start(fs, cg) + f->iblkno + i / f->inopb * f->frag;
            if (fs->desc.ops->read_block(fs, at, blk)) {
                if (!fs->quiet) printf("inode %u: cannot read it\n", cg * f->ipg + i);
                rep->errors++;
                continue;
            }
            int changed = 0;
            for (uint32_t j = 0; j < f->inopb; j++) {
                uint8_t *di = blk + j * f->dinosize;
                uint32_t ino = cg * f->ipg + i + j, was = g32(fs, di + DI2_CKHASH_AT);
                if (!ffs_dinode_rehash(fs, di))
                    continue;
                if (!fs->quiet) printf("inode %u: check hash wrong\n", ino);
                rep->errors++;
                if (ffs_may_mend(fs, mode, ask, "rewrite inode %u", ino))
                    changed = 1;
                else
                    bo->put32(di + DI2_CKHASH_AT, was);
            }
            if (changed && fs->desc.ops->write_block(fs, at, blk)) {
                if (!fs->quiet) printf("inode %u: cannot write its block\n", cg * f->ipg + i);
                rep->errors++;
            }
        }
    }
    filsys_free(FILSYS_AL_BLOCK, blk, fs->desc.bsize);
}

/* The checker's walk of the free space: mark the free fragments, and check
 * everything the groups and the superblock say about them. */
void ffs_walk_free(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_check_t *rep) {
    const ffs_state *f = &fs->ffs;
    uint64_t total[4] = { 0, 0, 0, 0 }, shown = 0;
    uint8_t *iused = filsys_alloc(FILSYS_AL_SCRATCH, (f->ipg + 7) / 8, 0);
    if (!iused) {
        rep->errors++;
        return;
    }
    for (uint32_t cg = 0; cg < f->ncg; cg++) {
        uint8_t *b;
        uint32_t ndir;
        if (cg_read(fs, cg, &b)) {
            if (!fs->quiet) printf("cylinder group %u: bad header\n", cg);
            rep->errors++;
            continue;
        }
        const uint8_t *map = b + freemap_off(fs, b);
        filsys_bno_t base = (filsys_bno_t)cg * f->fpg;
        for (uint32_t i = 0; i < cg_ndblk(fs, cg); i++) {
            if (!bit_get(map, i))
                continue;
            filsys_bno_t at = base + i;
            uint8_t m = (uint8_t)(1u << (at & 7));
            if (cx->bmap[at >> 3] & m) {
                if (shown++ < 10)
                    if (!fs->quiet) printf("fragment %llu is in use and marked free\n", at);
                cx->dup_blocks++;
                rep->errors++;
            } else {
                cx->bmap[at >> 3] |= m;
                rep->free_blocks++;
            }
        }
        if (cg_inodes(fs, cg, iused, &ndir)) {
            if (!fs->quiet) printf("cylinder group %u: cannot read its inodes\n", cg);
            rep->errors++;
        } else {
            check_group(fs, cg, b, iused, ndir, rep);
            rep->errors += di_blocks(fs, cg, iused, 0);
        }
        for (int i = 0; i < 4; i++)
            total[i] += g32(fs, f->cs + cg * CS_SIZE + 4 * (uint32_t)i);
        cg_drop(fs, b);
    }
    if (total[0] != f->ndir || total[1] != f->nbfree || total[2] != f->nifree ||
        total[3] != f->nffree) {
        if (!fs->quiet) printf("superblock totals wrong\n");
        rep->errors++;
    }
    filsys_free(FILSYS_AL_SCRATCH, iused, (f->ipg + 7) / 8);
    ffs_check_marks(fs);
}

/* A new header and empty maps for group `cg` in `b` (cgsize zeroed bytes),
 * laid out as newfs does: the header, the per-cylinder tables of the old
 * layout (`cpg` cylinders of `nrpos` rotational positions), the inode map, the
 * free map, then the cluster summary and map.  -1 if that does not fit. */
int ffs_cg_layout(const filsys_edition_t *fs, uint32_t cg, uint8_t *b,
                  uint32_t cpg, uint32_t nrpos) {
    const ffs_state *f = &fs->ffs;
    const byte_order_ops_t *bo = fs->desc.bo;
    /* a 4.2BSD group has no table sized by nrpos, which NeXT leaves all ones */
    if (cpg > 4096 || (!f->oldcg && nrpos > 64))
        return -1;
    /* newfs's rule, which fsck_ffs holds the last group to: ncyl % cpg */
    uint16_t ncyl = (uint16_t)(cg == f->ncg - 1 && cpg ? f->ncg % cpg : cpg);
    if (f->oldcg) {
        bo->put32(b + OCG_MAGIC_OFF, CG_MAGIC);
        bo->put32(b + CG_CGX, cg);
        bo->put16(b + CG_NCYL,
                  cg == f->ncg - 1 ? (uint16_t)(g32(fs, f->sb + SB_OLD_NCYL) % cpg)
                                   : (uint16_t)cpg);
        bo->put16(b + CG_NIBLK, (uint16_t)f->ipg);
        bo->put32(b + CG_NDBLK, cg_ndblk(fs, cg));
        return 0;
    }
    if (f->ufs2)
        ncyl = 0, cpg = 0, nrpos = 0;   /* no cylinders, no rotational tables */
    uint64_t boff = CG_HDR + 4ull * cpg;
    uint64_t iused = boff + 2ull * cpg * nrpos;
    uint64_t free = iused + (f->ipg + 7) / 8;
    uint64_t next = free + (f->fpg + 7) / 8;
    uint64_t sum = 0, clu = 0;
    if (f->contigsumsize) {
        /* entry 0 of the summary is never used, and overlaps what is before */
        sum = ((next + 3) & ~(uint64_t)3) - 4;
        clu = sum + 4ull * (f->contigsumsize + 1);
        next = clu + (f->fpg / f->frag + 7) / 8;
    }
    if (next > f->cgsize)
        return -1;
    uint32_t ndblk = cg_ndblk(fs, cg);
    bo->put32(b + CG_MAGIC_OFF, CG_MAGIC);
    bo->put32(b + CG_CGX, cg);
    bo->put32(b + CG_NDBLK, ndblk);
    if (f->ufs2) {
        uint32_t init = 2 * f->inopb;   /* newfs sets up two inode blocks */
        bo->put32(b + CG_FFS2_NIBLK, f->ipg);
        bo->put32(b + CG_INITEDIBLK, init < f->ipg ? init : f->ipg);
    } else {
        bo->put16(b + CG_NCYL, ncyl);
        bo->put16(b + CG_NIBLK, (uint16_t)f->ipg);
        bo->put32(b + CG_BTOTOFF, CG_HDR);
        bo->put32(b + CG_BOFF, (uint32_t)boff);
    }
    bo->put32(b + CG_IUSEDOFF, (uint32_t)iused);
    bo->put32(b + CG_FREEOFF, (uint32_t)free);
    bo->put32(b + CG_NEXTFREEOFF, (uint32_t)next);
    bo->put32(b + CG_CLUSTERSUMOFF, (uint32_t)sum);
    bo->put32(b + CG_CLUSTEROFF, (uint32_t)clu);
    bo->put32(b + CG_NCLUSTERBLKS, f->contigsumsize ? ndblk / f->frag : 0);
    return 0;
}

/* Rebuild every group's maps and counts, the summary area and the superblock
 * totals from the used map `cx` and the inodes.  Returns the free fragments,
 * or 0 with nothing written if the files cannot all be read. */
filsys_bno_t ffs_makefree(filsys_edition_t *fs, filsys_chkctx_t *cx) {
    ffs_state *f = &fs->ffs;
    for (uint32_t ino = FFS_ROOTINO; ino <= fs->maxino; ino++) {
        filsys_inode_t ip;
        if (fs->desc.ops->inode->read_inode(fs, ino, &ip)) {
            if (!fs->quiet) printf("inode %u unreadable: clear it first (-C %u)\n", ino, ino);
            return 0;
        }
    }
    uint32_t cpg = g32(fs, f->sb + SB_OLD_CPG);
    uint32_t nrpos = g32(fs, f->sb + SB_OLD_NRPOS);
    uint8_t *iused = filsys_alloc(FILSYS_AL_SCRATCH, (f->ipg + 7) / 8, 0);
    uint64_t total[4] = { 0, 0, 0, 0 };
    int failed = !iused;
    for (uint32_t cg = 0; cg < f->ncg && !failed; cg++) {
        uint8_t *b;
        uint32_t ndir;
        if (cg_read(fs, cg, &b)) {
            b = filsys_alloc(FILSYS_AL_BLOCK, f->cgsize, 1);
            if (b && ffs_cg_layout(fs, cg, b, cpg, nrpos)) {
                cg_drop(fs, b);
                b = NULL;
            }
        }
        if (!b || cg_inodes(fs, cg, iused, &ndir)) {
            if (b)
                cg_drop(fs, b);
            failed = 1;
            break;
        }
        uint8_t *map = b + freemap_off(fs, b);
        filsys_bno_t base = (filsys_bno_t)cg * f->fpg;
        uint32_t ndblk = cg_ndblk(fs, cg);
        for (uint32_t i = 0; i < f->fpg; i++) {
            filsys_bno_t at = base + i;
            bit_put(map, i, i < ndblk && !(cx->bmap[at >> 3] >> (at & 7) & 1));
        }
        recount(fs, b, iused, ndir);
        memcpy(f->cs + cg * CS_SIZE, b + CG_NDIR, CS_SIZE);
        for (int i = 0; i < 4; i++)
            total[i] += g32(fs, b + CG_NDIR + 4 * i);
        failed = cg_write(fs, cg, b) != 0;
    }
    if (!failed) {
        f->ndir = total[0];
        f->nbfree = total[1];
        f->nifree = total[2];
        f->nffree = total[3];
        f->dirty = 1;
        failed = ffs_flush(fs) != 0;
    }
    for (uint32_t cg = 0; cg < f->ncg && !failed; cg++) {
        uint32_t ndir;
        if (!cg_inodes(fs, cg, iused, &ndir))
            (void)di_blocks(fs, cg, iused, 1);
    }
    if (iused)
        filsys_free(FILSYS_AL_SCRATCH, iused, (f->ipg + 7) / 8);
    if (failed) {
        if (!fs->quiet) printf("rebuilding the free maps failed\n");
        return 0;
    }
    return (filsys_bno_t)f->nbfree * f->frag + f->nffree;
}

const alloc_ops_t ffs_alloc_ops = {
    .balloc = ffs_balloc,
    .bfree  = ffs_bfree,
    .ialloc = ffs_ialloc,
    .ifree  = ffs_ifree,
    .sync   = ffs_flush,
};
