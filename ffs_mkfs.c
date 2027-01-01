/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* ffs_mkfs.c - make a UFS1 volume in the 4.4BSD form or a UFS2 volume, with
 * the block size, reserve, groups and cluster maps each system's newfs chooses.
 * FreeBSD's, NetBSD's and OpenBSD's groups and inodes are theirs exactly; for
 * 4.4BSD and FreeBSD 2.2 to 4.11 the cylinder geometry is not imitated: one
 * cylinder to a group and no rotational tables.
 *
 * The superblock, empty inode tables and the root directory are written here;
 * the group headers, their maps and the summaries are then built by the
 * checker's rebuild (ffs_makefree), so there is one piece of code that knows
 * them. */
#include <config.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "filsys_ops.h"
#include "check.h"
#include "ffs.h"

enum {
    SECTOR = 512,
    BOOT = 8192,            /* the boot area, then the superblock's */
    BOOT2 = 65536,          /* where UFS2's superblock is */
    SBAREA = 8192,
    SBUSED = 1376,          /* bytes of struct fs */
    DINODE = 128,
    DINODE2 = 256,
    IPG_MAX = 32767,        /* the group header counts them in 16 bits */
    DIRBLK = 512,
    DIRBLK_NEXT = 1024,
    MINFREE_NEXT = 10,
    NEXT_SECTOR = 1024,     /* a NeXT drive's, and here the fragment */
    NEXT_NSECT = 32,
    NEXT_NTRAK = 16,
    NEXT_CPG = 16,
    MINFREE = 5,
    MINFREE_FBSD = 8,       /* FreeBSD's and DragonFly's */
    SYMLINKLEN = 60,
    SYMLINKLEN2 = 120,
};

typedef struct {
    uint32_t bsize, fsize, frag, sblkno, cblkno, iblkno, dblkno;
    uint32_t ncg, fpg, ipg, cssize, cgsize;
    uint32_t size;          /* in fragments */
    int ufs2;
    uint32_t boot, dinode;  /* the superblock's place, an inode's size */
    int flavor;             /* filsys_flavor_t, never NONE here */
    uint32_t maxcontig, contig;     /* cluster length, and the summary's */
} geometry;

static uint32_t units(uint64_t n, uint32_t unit) {
    return (uint32_t)filsys_div(n + unit - 1, unit);
}

static uint32_t frag_up(uint32_t n, uint32_t unit) {
    return units(n, unit) * unit;
}

/* One inode for every four fragments, in whole inode blocks. */
static uint32_t ipg_for(const geometry *g, uint32_t fpg) {
    uint32_t inopb = g->bsize / g->dinode, ipg = frag_up(units(fpg, 4), inopb);
    uint32_t max = IPG_MAX / inopb * inopb;
    return ipg < max ? ipg : max;
}

/* fs_maxcontig as each system's newfs sets it: the largest transfer in
 * blocks.  OpenBSD's fixes it at 1; FreeBSD 2.2 to 4.11's takes one off.
 * FreeBSD's MAXPHYS here is the 64-bit machines'. */
static uint32_t maxcontig_of(int flavor, uint32_t bsize) {
    uint32_t maxphys = 65536, less = 0, n;
    switch (flavor) {
    case FILSYS_FLAVOR_OPENBSD:   return 1;
    case FILSYS_FLAVOR_FREEBSD:   maxphys = 1u << 20; break;
    case FILSYS_FLAVOR_FREEBSD22: less = 1; break;
    case FILSYS_FLAVOR_FREEBSD45: maxphys = 1u << 17; less = 1; break;
    default:                      break;    /* 4.4BSD and NetBSD */
    }
    n = maxphys / bsize;
    return n > less + 1 ? n - less : 1;
}

static uint32_t cg_bytes(const geometry *g, uint32_t fpg) {
    /* OpenBSD's UFS2 keeps the old tables by cylinder too (fs_cpg 1,
     * fs_nrpos 1), and its fsck counts their 6 bytes, as UFS1's */
    int old_tables = !g->ufs2 || g->flavor == FILSYS_FLAVOR_OPENBSD;
    /* FreeBSD's CGSIZE: the cluster summary and map with the rest */
    uint32_t clusters = g->contig ? 4 * g->contig + units(fpg / g->frag, 8) : 0;
    return (old_tables ? CGHDR : CGHDR2) + units(ipg_for(g, fpg), 8) + units(fpg, 8) +
           clusters;
}

static uint32_t minfree_of(int flavor) {
    return flavor == FILSYS_FLAVOR_FREEBSD || flavor == FILSYS_FLAVOR_FREEBSD22 ||
           flavor == FILSYS_FLAVOR_FREEBSD45 ? MINFREE_FBSD : MINFREE;
}

/* The block size each newfs takes when it is given none. */
static uint32_t default_bsize(int flavor, uint64_t sectors) {
    switch (flavor) {
    case FILSYS_FLAVOR_44BSD:
    case FILSYS_FLAVOR_FREEBSD22: return 8192;
    case FILSYS_FLAVOR_FREEBSD:   return 32768;
    case FILSYS_FLAVOR_NETBSD:    /* by size; under 20 MB its 4096/512 */
        return sectors < 20u * 2048 ? 4096 : sectors < 1000u * 2048 ? 8192 :
               sectors < 128u * 1024 * 2048 ? 16384 : 32768;
    default:                      return 16384;
    }
}

/* The cylinder groups, as the newfs of each system chooses them. */
enum { MINCYLGRPS = 4 };

/* CGSIZE, as the systems' fs.h have it.  OpenBSD's UFS2 keeps the one-cylinder
 * tables as UFS1 does. */
static uint64_t cgsize_of(const ffs_shape *s, int rule, uint32_t ipg, uint32_t fpg) {
    int old = !s->ufs2 || rule == FFS_BY_OPENBSD;
    uint32_t hdr = rule == FFS_BY_NETBSD ? old ? CGHDR_NB : CGHDR2_NB : old ? CGHDR : CGHDR2;
    uint32_t clusters = s->contig ? 4 * s->contig + units(fpg / s->frag, 8) : 0;
    return (uint64_t)hdr + units(ipg, 8) + units(fpg, 8) + clusters;
}

static uint32_t cg_ipg(const ffs_shape *s, uint32_t fpg, uint32_t fpi) {
    return frag_up(units(fpg, fpi), s->bsize / s->dinode);
}

/* FreeBSD's and OpenBSD's: the smallest group that holds its inodes, then as
 * many blocks as its header block can map while there are four groups. */
static int growing_layout(const ffs_shape *s, uint32_t total, int rule, ffs_groups *g) {
    uint32_t inopb = s->bsize / s->dinode, inopf = inopb / s->frag;
    uint32_t fpi = rule == FFS_BY_FREEBSD ? 2 : 4;
    /* FreeBSD's header stays 8 bytes short of a block (CGSIZEFUDGE) */
    uint32_t room = rule == FFS_BY_OPENBSD ? s->bsize : s->bsize - 8;
    uint32_t minfpg, fpg, ipg;
    for (;; fpi--) {
        minfpg = fpi * inopb;
        /* on a tiny volume the newfs leave fpg as short as the volume; a
         * group is kept in whole blocks here, its map being built by them */
        if (minfpg > total)
            minfpg = frag_up(total, s->frag);
        fpg = frag_up(s->iblkno + 1, s->frag);
        if (fpg < minfpg)
            fpg = minfpg;
        ipg = cg_ipg(s, fpg, fpi);
        fpg = frag_up(s->iblkno + ipg / inopf, s->frag);
        if (fpg < minfpg)
            fpg = minfpg;
        ipg = cg_ipg(s, fpg, fpi);
        if (cgsize_of(s, rule, ipg, fpg) < room)
            break;
        if (fpi == 1)
            return -1;
    }
    if (rule == FFS_BY_OPENBSD) {
        for (;;) {
            fpg += s->frag;
            ipg = cg_ipg(s, fpg, fpi);
            if (total / fpg < MINCYLGRPS || cgsize_of(s, rule, ipg, fpg) > room ||
                (!s->ufs2 && ipg > 0x7fff))
                break;
        }
        fpg -= s->frag;
        ipg = cg_ipg(s, fpg, fpi);
    } else {
        for (; fpg < 0x7fffffffu; fpg += s->frag) {
            ipg = cg_ipg(s, fpg, fpi);
            if (s->ufs2 || ipg <= 0x7fff) {
                if (total / fpg < MINCYLGRPS)
                    break;
                if (cgsize_of(s, rule, ipg, fpg) < room)
                    continue;
                if (cgsize_of(s, rule, ipg, fpg) == room)
                    break;
            }
            fpg -= s->frag;
            ipg = cg_ipg(s, fpg, fpi);
            break;
        }
    }
    /* shorter groups until the last one is long enough to be used */
    while (total % fpg && total % fpg < frag_up(s->iblkno + ipg / inopf, s->frag)) {
        if (fpg <= s->frag)
            return -1;
        fpg -= s->frag;
        ipg = cg_ipg(s, fpg, fpi);
    }
    g->fpg = fpg;
    g->ipg = ipg;
    g->ncg = units(total, fpg);
    g->size = total;
    return 0;
}

/* NetBSD's: the inodes of the whole volume first, at one for every four
 * fragments, then the fewest groups whose headers fit. */
static int netbsd_layout(const ffs_shape *s, uint32_t total, ffs_groups *g) {
    uint32_t inopb = s->bsize / s->dinode, inopf = inopb / s->frag;
    if (total < s->iblkno + 3 * s->frag)
        return -1;
    uint32_t blocks = (total - s->iblkno) / (s->frag + 4 * inopb);
    uint32_t most = (total - s->iblkno) / s->frag - 2;
    if (!blocks)
        blocks = 1;
    if (blocks > most)
        blocks = most;
    if (blocks > 0x7ffffff8u / inopb)
        blocks = 0x7ffffff8u / inopb;
    uint64_t zero = cgsize_of(s, FFS_BY_NETBSD, 0, 0);
    uint64_t all = cgsize_of(s, FFS_BY_NETBSD, blocks * inopb, total);
    uint32_t ncg = units(all - zero, (uint32_t)(s->bsize - zero));
    if (ncg < MINCYLGRPS) {
        uint32_t u = total / 2 / (s->iblkno + blocks * s->frag);
        if (u > ncg)
            ncg = u;
        if (ncg > MINCYLGRPS)
            ncg = MINCYLGRPS;
        if (ncg > blocks)
            ncg = blocks;
    }
    if (!ncg)
        ncg = 1;
    uint32_t fpg = frag_up(frag_up(units(total, ncg), s->frag), 8);
    uint32_t ipg = ((blocks - 1) / ncg + 1) * inopb;
    uint64_t size = cgsize_of(s, FFS_BY_NETBSD, ipg, fpg);
    if (size > s->bsize) {
        uint64_t less = (size - s->bsize) * 8;
        if (less >= fpg)
            return -1;
        fpg -= (uint32_t)less;
        ncg = units(total, fpg);
        ipg = ((blocks - 1) / ncg + 1) * inopb;
    }
    /* a last group too short for its own metadata is left off */
    uint32_t last = total - fpg * (ncg - 1);
    if (ncg > 1 && last < s->iblkno + ipg / inopf) {
        ncg--;
        total -= last;
    }
    g->fpg = fpg;
    g->ipg = ipg;
    g->ncg = ncg;
    g->size = total;
    return 0;
}

/* The shape may come from a damaged superblock: nothing here may divide by
 * zero or run without end. */
int ffs_group_layout(const ffs_shape *s, uint32_t total, int rule, ffs_groups *out) {
    if (s->bsize < 4096 || s->bsize > 65536 || (s->bsize & (s->bsize - 1)) ||
        (s->frag != 1 && s->frag != 2 && s->frag != 4 && s->frag != 8) ||
        s->fsize != s->bsize / s->frag || (s->dinode != 128 && s->dinode != 256) ||
        s->contig > 16 || !total || total > 0x7fffffffu || !s->iblkno ||
        s->iblkno >= total)
        return -1;
    return rule == FFS_BY_NETBSD ? netbsd_layout(s, total, out)
                                 : growing_layout(s, total, rule, out);
}

/* The groups as the system's own newfs makes them (ffs_group_layout), and
 * what follows from them. */
static int plan_newfs(geometry *g, uint32_t total) {
    ffs_shape s = { g->bsize, g->fsize, g->frag, g->iblkno, g->contig, g->dinode, g->ufs2 };
    ffs_groups r;
    int rule = g->flavor == FILSYS_FLAVOR_OPENBSD ? FFS_BY_OPENBSD :
               g->flavor == FILSYS_FLAVOR_NETBSD ? FFS_BY_NETBSD : FFS_BY_FREEBSD;
    if (ffs_group_layout(&s, total, rule, &r))
        return -1;
    g->fpg = r.fpg;
    g->ipg = r.ipg;
    g->ncg = r.ncg;
    g->size = r.size;
    g->dblkno = g->iblkno + g->ipg / (g->bsize / g->dinode / g->frag);
    g->cssize = frag_up(g->ncg * 16, g->fsize);
    uint32_t old = !g->ufs2 || g->flavor == FILSYS_FLAVOR_OPENBSD;
    uint32_t hdr = g->flavor == FILSYS_FLAVOR_NETBSD ? old ? CGHDR_NB : CGHDR2_NB
                   : old ? CGHDR : CGHDR2;
    uint32_t clusters = g->contig ? 4 * g->contig + units(g->fpg / g->frag, 8) : 0;
    g->cgsize = frag_up(hdr + units(g->ipg, 8) + units(g->fpg, 8) + clusters, g->fsize);
    if (g->cgsize > g->bsize ||
        (uint64_t)r.size < (uint64_t)g->dblkno + g->cssize / g->fsize + 2 * g->frag ||
        g->dblkno + g->cssize / g->fsize + g->frag > g->fpg)
        return -1;
    return 0;
}

/* NeXTSTEP's: 4.2BSD groups of whole cylinders, everything in a group's
 * header at a fixed place, which bounds the cylinders and the inodes. */
static int plan_next(geometry *g, uint32_t total) {
    uint32_t spc = NEXT_NSECT * NEXT_NTRAK;     /* a sector is a fragment */
    uint32_t cpg = units(total, spc);
    if (cpg > NEXT_CPG)
        cpg = NEXT_CPG;
    g->fpg = cpg * spc;
    g->ipg = ipg_for(g, g->fpg);
    if (g->ipg > OCG_MAXIPG)
        g->ipg = OCG_MAXIPG;
    g->dblkno = g->iblkno + g->ipg / (g->bsize / g->dinode) * g->frag;
    g->ncg = units(total, g->fpg);
    if (g->ncg > 1 && total - (g->ncg - 1) * g->fpg < g->dblkno + g->frag) {
        g->ncg--;
        total = g->ncg * g->fpg;
    }
    g->size = total;
    g->cssize = frag_up(g->ncg * 16, g->fsize);
    g->cgsize = frag_up(OCG_FREE + units(g->fpg, 8), g->fsize);
    if (total < g->dblkno + g->cssize / g->fsize + 2 * g->frag ||
        g->dblkno + g->cssize / g->fsize + g->frag > g->fpg)
        return -1;
    return 0;
}

/* The groups of a volume of `total` fragments, or -1 if it is too small. */
static int plan(geometry *g, uint64_t total) {
    g->sblkno = frag_up(units(g->boot + SBAREA, g->fsize), g->frag);
    g->cblkno = g->sblkno + frag_up(units(SBAREA, g->fsize), g->frag);
    g->iblkno = g->cblkno + g->frag;
    if (total > 0x7fffffffu)
        return -1;
    if (g->flavor == FILSYS_FLAVOR_NEXTSTEP)
        return plan_next(g, (uint32_t)total);
    if (g->flavor == FILSYS_FLAVOR_OPENBSD || g->flavor == FILSYS_FLAVOR_NETBSD ||
        g->flavor == FILSYS_FLAVOR_FREEBSD)
        return plan_newfs(g, (uint32_t)total);

    /* as many fragments as a header of one block can map, but four groups
     * (their superblock copies) where the volume is big enough for them */
    uint32_t fpg = 8 * g->bsize / g->frag * g->frag;
    while (fpg > g->frag && cg_bytes(g, fpg) > g->bsize)
        fpg -= g->frag;
    if (total < fpg)
        fpg = frag_up((uint32_t)total, g->frag);
    uint32_t quarter = frag_up(units(total, 4), g->frag);
    if (quarter < fpg &&
        quarter >= 4 * (g->iblkno + ipg_for(g, quarter) / (g->bsize / g->dinode) * g->frag))
        fpg = quarter;
    g->fpg = fpg;
    g->ipg = ipg_for(g, fpg);
    g->dblkno = g->iblkno + g->ipg / (g->bsize / g->dinode) * g->frag;
    g->ncg = units(total, fpg);
    /* a last group too short for its own metadata is left off */
    if (g->ncg > 1 && total - (uint64_t)(g->ncg - 1) * fpg < g->dblkno + g->frag) {
        g->ncg--;
        total = (uint64_t)g->ncg * fpg;
    }
    g->size = (uint32_t)total;
    g->cssize = frag_up(g->ncg * 16, g->fsize);
    g->cgsize = frag_up(cg_bytes(g, fpg), g->fsize);
    /* room in the first group for the summaries, the root and a block */
    if (total < (uint64_t)g->dblkno + g->cssize / g->fsize + 2 * g->frag ||
        g->dblkno + g->cssize / g->fsize + g->frag > fpg)
        return -1;
    return 0;
}

static uint32_t shift_of(uint32_t v) {
    uint32_t n = 0;
    while (v >>= 1)
        n++;
    return n;
}

static void put64(const byte_order_ops_t *bo, uint8_t *p, uint64_t v) {
    bo->put32(p, bo == &bo_be ? (uint32_t)(v >> 32) : (uint32_t)v);
    bo->put32(p + 4, bo == &bo_be ? (uint32_t)v : (uint32_t)(v >> 32));
}

static void superblock(const byte_order_ops_t *bo, const geometry *g,
                       uint8_t *sb) {
    uint32_t now = (uint32_t)filsys_now();
    uint32_t nspf = g->fsize / SECTOR, nindir = g->bsize / (g->ufs2 ? 8 : 4);
    uint32_t csfrags = g->cssize / g->fsize;
    uint32_t dsize = g->size - g->sblkno - g->ncg * (g->dblkno - g->sblkno) - csfrags;
    uint64_t maxfile = (12 + nindir + (uint64_t)nindir * nindir +
                        (uint64_t)nindir * nindir * nindir) * g->bsize - 1;
    const struct { uint16_t at; uint32_t v; } word[] = {
        { 8, g->sblkno }, { 12, g->cblkno }, { 16, g->iblkno }, { 20, g->dblkno },
        { 28, 0xffffffffu },                    /* cgmask: no rotation */
        { 32, now }, { 36, g->size }, { 40, dsize }, { 44, g->ncg },
        { 48, g->bsize }, { 52, g->fsize }, { 56, g->frag }, { 60, minfree_of(g->flavor) },
        { 68, 60 },                             /* rps */
        { 72, ~(g->bsize - 1) }, { 76, ~(g->fsize - 1) },
        { 80, shift_of(g->bsize) }, { 84, shift_of(g->fsize) },
        { 92, nindir }, { 96, shift_of(g->frag) },
        { 100, shift_of(nspf) },
        { 104, frag_up(SBUSED, g->fsize) }, { 116, nindir },
        { 120, g->bsize / DINODE }, { 124, nspf },
        { 132, g->fpg * nspf }, { 136, 1 },
        { 144, now }, { 148, now * 2654435761u },  /* the volume's id */
        { 152, g->dblkno }, { 156, g->cssize }, { 160, g->cgsize },
        { 168, g->fpg * nspf }, { 172, g->fpg * nspf }, { 176, g->ncg },
        { 180, 1 }, { 184, g->ipg }, { 188, g->fpg },
        { 1196, 16384 }, { 1200, 64 },          /* expected file and dir sizes */
        { 1320, SYMLINKLEN }, { 1324, 2 },      /* 4.4BSD inodes */
        { 1356, 1 }, { 1360, 1 },
        { 1372, FFS_UFS1_MAGIC },
    };
    /* UFS2 keeps its sizes, totals and times in 64 bits further on, and
     * leaves UFS1's fields for them empty */
    const struct { uint16_t at; uint32_t v; } word2[] = {
        { 8, g->sblkno }, { 12, g->cblkno }, { 16, g->iblkno }, { 20, g->dblkno },
        { 44, g->ncg }, { 48, g->bsize }, { 52, g->fsize }, { 56, g->frag },
        { 60, minfree_of(g->flavor) },
        { 72, ~(g->bsize - 1) }, { 76, ~(g->fsize - 1) },
        { 80, shift_of(g->bsize) }, { 84, shift_of(g->fsize) },
        { 92, nindir }, { 96, shift_of(g->frag) },
        { 100, shift_of(nspf) },
        { 104, frag_up(SBUSED, g->fsize) }, { 116, nindir },
        { 120, g->bsize / DINODE2 },
        { 144, now }, { 148, now * 2654435761u },
        { 156, g->cssize }, { 160, g->cgsize },
        { 184, g->ipg }, { 188, g->fpg },
        { 860, g->bsize },
        { 1196, 16384 }, { 1200, 64 },
        { 1320, SYMLINKLEN2 },
        { 1372, FFS_UFS2_MAGIC },
    };
    memset(sb, 0, SBUSED);
    if (g->ufs2)
        for (size_t i = 0; i < sizeof word2 / sizeof word2[0]; i++)
            bo->put32(sb + word2[i].at, word2[i].v);
    else
        for (size_t i = 0; i < sizeof word / sizeof word[0]; i++)
            bo->put32(sb + word[i].at, word[i].v);
    sb[209] = 1;                                /* clean */
    bo->put32(sb + 88, g->maxcontig);
    bo->put32(sb + 1316, g->contig);            /* fs_contigsumsize */
    /* The marks of whose newfs it was (ffs_flavor reads them back).  The
     * plain 4.4BSD UFS1 has the "updated flags" bit clear and maxbsize zero;
     * the three BSDs set them once they have the volume (OpenBSD, NetBSD and
     * FreeBSD mounting it do the same), and FreeBSD adds the time of the last
     * mount.  For UFS2 maxbsize is OpenBSD's zero or the others' block size,
     * and the old inode format is FreeBSD's 0 or the others' 4.4BSD 2.  OpenBSD
     * also keeps one cylinder to a group (fs_cpg 1) and the old table
     * format 1 where the others leave them 0, and its fsck wants that. */
    if (g->flavor == FILSYS_FLAVOR_FREEBSD22 || g->flavor == FILSYS_FLAVOR_FREEBSD45) {
        /* what tells its volumes from 4.4BSD's: an identifier, the time and a
         * number that, as random() gives, has its top bit clear */
        bo->put32(sb + 144, now);
        bo->put32(sb + 148, (now * 1103515245u & 0x7fffffffu) | 1u);
    } else if (!g->ufs2 && g->flavor != FILSYS_FLAVOR_44BSD) {
        sb[211] |= 0x80;
        bo->put32(sb + 860, g->bsize);
        if (g->flavor == FILSYS_FLAVOR_FREEBSD)
            bo->put32(sb + 1208, now);
    }
    if (g->flavor == FILSYS_FLAVOR_44BSD || g->flavor == FILSYS_FLAVOR_FREEBSD22) {
        bo->put32(sb + 1196, 0);    /* fs_avgfilesize and fs_avgfpdir: */
        bo->put32(sb + 1200, 0);    /* neither system has them */
    }
    if (g->ufs2) {
        if (g->flavor == FILSYS_FLAVOR_OPENBSD) {
            bo->put32(sb + 124, g->fsize / SECTOR);     /* fs_nspf */
            bo->put32(sb + 136, 1);                     /* fs_interleave */
            bo->put32(sb + 860, 0);
            bo->put32(sb + 180, 1);   /* fs_cpg: its fsck refuses 0 */
            bo->put32(sb + 1356, 1);  /* the old rotational tables' format: */
            bo->put32(sb + 1360, 1);  /* its fsck does not know 0 */
        }
        if (g->flavor != FILSYS_FLAVOR_FREEBSD)
            bo->put32(sb + 1324, 2);
        if (g->flavor == FILSYS_FLAVOR_NETBSD)
            sb[211] |= 0x80;
    }
    if (g->flavor == FILSYS_FLAVOR_FREEBSD) {
        /* as its newfs: where this superblock is, and for UFS2 check hashes
         * of the superblock, the groups and the inodes, with their flag */
        put64(bo, sb + 992, g->boot);
        /* blocks a file takes from a group before moving on: by 8-byte
         * addresses, UFS1's too; the device's size; the room kept in each
         * group for directories and indirect blocks, half the reserve */
        bo->put32(sb + 92, g->bsize / 8);
        put64(bo, sb + 872, g->size);
        put64(bo, sb + 880, (uint64_t)(g->fpg * MINFREE_FBSD / 200 / g->frag * g->frag));
        if (g->ufs2) {
            sb[211] |= 0x80;
            bo->put32(sb + 1308, CK_SUPERBLOCK | CK_CYLGRP | CK_INODE);
            bo->put32(sb + 1312, FLAGS_METACKHASH | FLAGS_DOSOFTDEP);
        }
    }
    /* the 64-bit copies, which 4.4BSD and FreeBSD 2.2 to 4.11 do not have */
    if (g->flavor != FILSYS_FLAVOR_44BSD && g->flavor != FILSYS_FLAVOR_FREEBSD22 &&
        g->flavor != FILSYS_FLAVOR_FREEBSD45) {
        put64(bo, sb + 1000, g->boot);
        put64(bo, sb + 1072, now);
        put64(bo, sb + 1080, g->size);
        put64(bo, sb + 1088, dsize);
        put64(bo, sb + 1096, g->dblkno);
    }
    put64(bo, sb + 1328, maxfile);
    put64(bo, sb + 1336, g->bsize - 1);
    put64(bo, sb + 1344, g->fsize - 1);
}

/* The 4.3BSD superblock NeXTSTEP's newfs writes, with 4.2BSD's groups: no
 * inode format, cluster or table-format fields, which are all ones, and no
 * rotational tables (fs_cpc 0). */
static void superblock_next(const byte_order_ops_t *bo, const geometry *g,
                            uint8_t *sb) {
    uint32_t now = (uint32_t)filsys_now();
    uint32_t csfrags = g->cssize / g->fsize, spc = NEXT_NSECT * NEXT_NTRAK;
    uint32_t dsize = g->size - g->sblkno - g->ncg * (g->dblkno - g->sblkno) - csfrags;
    uint32_t percs = g->bsize / 16;         /* summaries to a block */
    const struct { uint16_t at; uint32_t v; } word[] = {
        { 8, g->sblkno }, { 12, g->cblkno }, { 16, g->iblkno }, { 20, g->dblkno },
        { 28, 0xffffffffu },                    /* cgmask: no rotation */
        { 32, now }, { 36, g->size }, { 40, dsize }, { 44, g->ncg },
        { 48, g->bsize }, { 52, g->fsize }, { 56, g->frag }, { 60, MINFREE_NEXT },
        { 68, 60 },
        { 72, ~(g->bsize - 1) }, { 76, ~(g->fsize - 1) },
        { 80, shift_of(g->bsize) }, { 84, shift_of(g->fsize) },
        { 88, 1 }, { 92, g->bsize / 4 }, { 96, shift_of(g->frag) },
        { 100, shift_of(g->fsize / NEXT_SECTOR) },
        { 104, frag_up(SBUSED, g->fsize) },
        { 108, ~(percs - 1) }, { 112, shift_of(percs) },
        { 116, g->bsize / 4 }, { 120, g->bsize / DINODE },
        { 124, g->fsize / NEXT_SECTOR },
        { 144, now }, { 148, now * 2654435761u },
        { 152, g->dblkno }, { 156, g->cssize }, { 160, g->cgsize },
        { 164, NEXT_NTRAK }, { 168, NEXT_NSECT }, { 172, spc },
        { 176, units(g->size, spc) }, { 180, g->fpg / spc },
        { 184, g->ipg }, { 188, g->fpg },
        { 1372, FFS_UFS1_MAGIC },
    };
    memset(sb, 0, SBUSED);
    for (size_t i = 0; i < sizeof word / sizeof word[0]; i++)
        bo->put32(sb + word[i].at, word[i].v);
    /* NeXT fills from 1312; the word there is left zero, since a later system
     * reads flags in it and NetBSD refuses -1 */
    memset(sb + 1316, 0xff, 1372 - 1316);
    sb[209] = 1;                                /* clean */
}

static int put(filsys_edition_t *fs, const void *buf, size_t n, uint64_t off) {
    return fs->io->write(fs, buf, n, (off_t)(fs->base + off)) ? -EIO : 0;
}

/* The root's one directory block: "." and "..", which fills the rest. */
static void root_dir(const byte_order_ops_t *bo, uint8_t *d, uint32_t size, int old) {
    memset(d, 0, size);
    for (int i = 0; i < 2; i++) {
        uint8_t *e = d + 12 * i;
        bo->put32(e, FFS_ROOTINO);
        bo->put16(e + 4, (uint16_t)(i ? size - 12 : 12));
        if (old) {                      /* 4.2BSD: a 16-bit length, no type */
            bo->put16(e + 6, (uint16_t)(i + 1));
        } else {
            e[6] = 4;                   /* DT_DIR */
            e[7] = (uint8_t)(i + 1);
        }
        memcpy(e + 8, "..", (size_t)i + 1);
    }
}

/* A UFS1 superblock where a UFS2 volume keeps its boot area would be found
 * first: clear one, as FreeBSD's newfs does. */
static int drop_ufs1(filsys_edition_t *fs, const uint8_t *zero) {
    uint8_t magic[4];
    if (fs->io->read(fs, magic, 4, (off_t)(fs->base + BOOT + 1372)))
        return -EIO;
    if (bo_le.get32(magic) != FFS_UFS1_MAGIC && bo_be.get32(magic) != FFS_UFS1_MAGIC)
        return 0;
    return put(fs, zero, 4096, BOOT);
}

int ffs_mkfs(filsys_edition_t *fs, uint64_t sectors, uint32_t bsize,
             int flavor, const char **why) {
    int ufs2 = fs->desc.magic == FFS_UFS2_MAGIC;
    if (flavor == FILSYS_FLAVOR_NONE)
        flavor = FILSYS_FLAVOR_OPENBSD;
    int next = flavor == FILSYS_FLAVOR_NEXTSTEP;
    if (ufs2 && next) {
        *why = "NeXTSTEP has no UFS2";
        return -EINVAL;
    }
    if (next && bsize && bsize != 8192) {
        *why = "a NeXTSTEP volume has blocks of 8192 bytes";
        return -EINVAL;
    }
    if (next)
        bsize = 8192;
    uint32_t dirblk = next ? DIRBLK_NEXT : DIRBLK;
    if (ufs2 && (flavor == FILSYS_FLAVOR_44BSD || flavor == FILSYS_FLAVOR_FREEBSD22 ||
                 flavor == FILSYS_FLAVOR_FREEBSD45)) {
        *why = "UFS2 is not 4.4BSD's or FreeBSD 2.2 to 4.11's: -T is openbsd, netbsd or freebsd for it";
        return -EINVAL;
    }
    geometry g = { .bsize = bsize ? bsize : default_bsize(flavor, sectors), .ufs2 = ufs2,
                   .boot = ufs2 ? BOOT2 : BOOT,
                   .dinode = ufs2 ? DINODE2 : DINODE, .flavor = flavor };
    g.maxcontig = maxcontig_of(flavor, g.bsize ? g.bsize : 1);
    g.contig = g.maxcontig > 16 ? 16 : g.maxcontig > 1 ? g.maxcontig : 0;
    if (g.bsize < 4096 || g.bsize > 65536 || (g.bsize & (g.bsize - 1))) {
        *why = "the block size is a power of two from 4096 to 65536";
        return -EINVAL;
    }
    g.fsize = g.bsize / 8;
    g.frag = 8;
    if (plan(&g, filsys_div(sectors * SECTOR, g.fsize))) {
        *why = ufs2 ? "the volume is too small, or too large, for UFS2"
                    : "the volume is too small, or too large, for UFS1";
        return -EINVAL;
    }
    const byte_order_ops_t *bo = fs->desc.bo;
    uint8_t *blk = filsys_alloc(FILSYS_AL_BLOCK, g.bsize, 1);
    /* fs_sbsize: what a copy's check hash covers */
    size_t sbn = frag_up(SBUSED, g.fsize);
    uint8_t *sb = filsys_alloc(FILSYS_AL_SCRATCH, sbn, 1);
    size_t mapsize = ((size_t)g.size + 7) / 8;
    filsys_chkctx_t cx = { 0 };
    cx.bmap = filsys_alloc(FILSYS_AL_SCRATCH, mapsize, 1);
    int rc = blk && sb && cx.bmap ? 0 : -ENOMEM;

    /* Nothing left of what was there before the first group's header.  A
     * slice that begins with its disk label has the label and the bootstrap
     * in the boot area: that stays, as under BSD's newfs. */
    uint32_t from = filsys_label_guards(fs, fs->base, g.boot) ? g.boot : 0;
    for (uint32_t at = from; !rc && at < g.boot + SBAREA; at += 4096)
        rc = put(fs, blk, 4096, at);
    if (!rc && from && ufs2)
        rc = drop_ufs1(fs, blk);
    /* every group: an empty header block and empty inodes */
    for (uint32_t cg = 0; !rc && cg < g.ncg; cg++) {
        uint64_t start = (uint64_t)cg * g.fpg;
        for (uint32_t f = g.cblkno; !rc && f < g.dblkno; f += g.frag)
            rc = put(fs, blk, g.bsize, (start + f) * g.fsize);
    }
    for (uint32_t f = 0; !rc && f < g.cssize / g.fsize; f++)
        rc = put(fs, blk, g.fsize, ((uint64_t)g.dblkno + f) * g.fsize);

    uint32_t rootfrag = g.dblkno + g.cssize / g.fsize;
    if (!rc) {
        root_dir(bo, blk, dirblk, next);
        rc = put(fs, blk, g.fsize, (uint64_t)rootfrag * g.fsize);
    }
    if (!rc) {
        if (next)
            superblock_next(bo, &g, sb);
        else
            superblock(bo, &g, sb);
        rc = put(fs, sb, sbn, g.boot);
    }
    if (!rc) {
        /* bound as for a check, which asks only that the groups be readable:
         * the flavour's marks may be ones that writing refuses to mount */
        fs->readonly = 1;
        fs->desc.repair = 1;
        rc = ffs_bind(fs, sb);
        fs->readonly = 0;
    }
    if (!rc) {
        filsys_inode_t root = { 0 };
        root.ino = FFS_ROOTINO;
        root.mode = fs->desc.ifdir | 0755;
        root.nlink = 2;
        root.size = dirblk;
        root.atime = root.mtime = root.ctime = filsys_now();
        root.addr[0] = rootfrag;
        rc = ffs_clear_inode(fs, FFS_ROOTINO);
        /* not through write_inode: the groups that count it are not made */
        if (!rc)
            rc = ffs_put_root(fs, &root);
    }
    if (!rc) {
        ffs_claim_meta(fs, &cx);
        cx.bmap[rootfrag >> 3] |= (uint8_t)(1u << (rootfrag & 7));
        if (!ffs_makefree(fs, &cx))
            rc = -EIO;
    }
    /* One cylinder to a group leaves the last group's cylinder count to the
     * BSDs' own rules, which differ: OpenBSD's (and NetBSD's, for a volume
     * without the updated-flags bit) is the count modulo the groups' own, 0;
     * FreeBSD's, and NetBSD's with the bit, is 1.  Each one's fsck reports the
     * other's as "summary information bad". */
    if (!rc && !ufs2 && (flavor == FILSYS_FLAVOR_FREEBSD || flavor == FILSYS_FLAVOR_NETBSD ||
                         flavor == FILSYS_FLAVOR_FREEBSD22 ||
                         flavor == FILSYS_FLAVOR_FREEBSD45)) {
        uint64_t at = ((uint64_t)(g.ncg - 1) * g.fpg + g.cblkno) * g.fsize;
        uint8_t *hdr = blk;
        rc = fs->io->read(fs, hdr, g.bsize, (off_t)(fs->base + at)) ? -EIO : 0;
        if (!rc) {
            bo->put16(hdr + 16, 1);
            rc = put(fs, hdr, g.bsize, at);
        }
    }
    /* a copy of the superblock in every group, for fsck -b */
    if (!rc)
        rc = fs->io->read(fs, sb, sbn,
                          (off_t)(fs->base + g.boot)) ? -EIO : 0;
    for (uint32_t cg = 0; !rc && cg < g.ncg; cg++) {
        uint64_t at = ((uint64_t)cg * g.fpg + g.sblkno) * g.fsize;
        if (flavor == FILSYS_FLAVOR_FREEBSD) {      /* each copy says where it is */
            put64(bo, sb + 992, at);
            if (ufs2) {
                bo->put32(sb + 1304, 0);
                bo->put32(sb + 1304, ffs_crc32c(~(uint32_t)0, sb, bo->get32(sb + 104)));
            }
        }
        rc = put(fs, sb, sbn, at);
    }
    ffs_forget(fs);
    if (rc)
        *why = rc == -ENOMEM ? "out of memory" : "write error";
    if (cx.bmap)
        filsys_free(FILSYS_AL_SCRATCH, cx.bmap, mapsize);
    if (sb)
        filsys_free(FILSYS_AL_SCRATCH, sb, sbn);
    if (blk)
        filsys_free(FILSYS_AL_BLOCK, blk, g.bsize);
    return rc;
}

const char *ffs_flavor_name(int flavor) {
    switch (flavor) {
    case FILSYS_FLAVOR_44BSD:   return "4.4BSD";
    case FILSYS_FLAVOR_OPENBSD: return "OpenBSD";
    case FILSYS_FLAVOR_NETBSD:  return "NetBSD";
    case FILSYS_FLAVOR_FREEBSD: return "FreeBSD";
    case FILSYS_FLAVOR_FREEBSD22: return "FreeBSD 2.2";
    case FILSYS_FLAVOR_FREEBSD45: return "FreeBSD 4.5";
    case FILSYS_FLAVOR_NEXTSTEP: return "NeXTSTEP";
    default:                    return "";
    }
}
