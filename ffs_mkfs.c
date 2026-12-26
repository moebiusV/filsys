/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* ffs_mkfs.c - make a UFS1 volume in the 4.4BSD form or a UFS2 volume, with
 * the layouts BSD's newfs -O1 and -O2 give: one cylinder to a group, no
 * rotational tables to speak of, and the cluster maps each one's newfs makes.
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
    /* what FreeBSD's CGSIZE counts besides the two maps, which must fit a
     * block or it refuses the superblock: the header, one spare word, and for
     * UFS1 the one-cylinder tables */
    CGHDR = 178,
    CGHDR2 = 172,
    DIRBLK = 512,
    MINFREE = 5,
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

/* The groups of a volume of `total` fragments, or -1 if it is too small. */
static int plan(geometry *g, uint64_t total) {
    g->sblkno = frag_up(units(g->boot + SBAREA, g->fsize), g->frag);
    g->cblkno = g->sblkno + frag_up(units(SBAREA, g->fsize), g->frag);
    g->iblkno = g->cblkno + g->frag;
    if (total > 0x7fffffffu)
        return -1;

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
        { 48, g->bsize }, { 52, g->fsize }, { 56, g->frag }, { 60, MINFREE },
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
        { 60, MINFREE },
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
        if (g->ufs2) {
            sb[211] |= 0x80;
            bo->put32(sb + 1308, CK_SUPERBLOCK | CK_CYLGRP | CK_INODE);
            bo->put32(sb + 1312, FLAGS_METACKHASH);
        }
    }
    put64(bo, sb + 1000, g->boot);
    put64(bo, sb + 1072, now);
    put64(bo, sb + 1080, g->size);
    put64(bo, sb + 1088, dsize);
    put64(bo, sb + 1096, g->dblkno);
    put64(bo, sb + 1328, maxfile);
    put64(bo, sb + 1336, g->bsize - 1);
    put64(bo, sb + 1344, g->fsize - 1);
}

static int put(filsys_edition_t *fs, const void *buf, size_t n, uint64_t off) {
    return fs->io->write(fs, buf, n, (off_t)(fs->base + off)) ? -EIO : 0;
}

/* The root's one directory block: "." and "..", which fills the rest. */
static void root_dir(const byte_order_ops_t *bo, uint8_t *d) {
    memset(d, 0, DIRBLK);
    for (int i = 0; i < 2; i++) {
        uint8_t *e = d + 12 * i;
        bo->put32(e, FFS_ROOTINO);
        bo->put16(e + 4, i ? DIRBLK - 12 : 12);
        e[6] = 4;                       /* DT_DIR */
        e[7] = (uint8_t)(i + 1);
        memcpy(e + 8, "..", (size_t)i + 1);
    }
}

int ffs_mkfs(filsys_edition_t *fs, uint64_t sectors, uint32_t bsize,
             int flavor, const char **why) {
    int ufs2 = fs->desc.magic == FFS_UFS2_MAGIC;
    if (flavor == FILSYS_FLAVOR_NONE)
        flavor = FILSYS_FLAVOR_OPENBSD;
    if (ufs2 && (flavor == FILSYS_FLAVOR_44BSD || flavor == FILSYS_FLAVOR_FREEBSD22 ||
                 flavor == FILSYS_FLAVOR_FREEBSD45)) {
        *why = "UFS2 is not 4.4BSD's or FreeBSD 2.2 to 4.11's: -T is openbsd, netbsd or freebsd for it";
        return -EINVAL;
    }
    geometry g = { .bsize = bsize ? bsize : ufs2 ? 32768 : 16384, .ufs2 = ufs2,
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

    /* nothing left of what was there before the first group's header */
    for (uint32_t at = 0; !rc && at < g.boot + SBAREA; at += 4096)
        rc = put(fs, blk, 4096, at);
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
        root_dir(bo, blk);
        rc = put(fs, blk, g.fsize, (uint64_t)rootfrag * g.fsize);
    }
    if (!rc) {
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
        root.size = DIRBLK;
        root.atime = root.mtime = root.ctime = (uint32_t)filsys_now();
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
    default:                    return "";
    }
}
