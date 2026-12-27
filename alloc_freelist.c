/* alloc_freelist.c - the free-list block/inode allocator and its check driver (split from v7fs.c along its allocator/dir seams).
 *
 * SPDX-License-Identifier: ISC */
#include "filsys_sys.h"

#include "v7fs.h"
#include "filsys_ops.h"
#include "check.h"
#include "instrument.h"

int v7fs_balloc(filsys_edition_t *fs, filsys_bno_t *bno);

static int v7fs_balloc_buf(filsys_edition_t *fs, filsys_bno_t *bno, uint8_t *buf, uint8_t *z)
{
    if (fs->fl.nfree == 0)
        return -ENOSPC;   /* no cached blocks and no dump block to reload */

    filsys_bno_t blk = fs->fl.free[--fs->fl.nfree];
    if (blk == 0)
        return -ENOSPC;

    /* Range-check before touching the free list: on a corrupt image a bogus
     * block number must be rejected here, not after it has been used to reload
     * the in-core free list with garbage. */
    if (blk < v7_data_first(fs) || blk >= fs->fsize)
        return -EIO;   /* badblock: refuse garbage */

    if (fs->fl.nfree == 0) {
        /* Just popped the bottom of the stack: it is a free-list block. */
        if (v7fs_read_block(fs, blk, buf))
            return -EIO;
        uint32_t count = fs->desc.df_nfree_wid == 4 ? fs->desc.bo->get32(buf + 0)
                                                 : fs->desc.bo->get16(buf + 0);
        if (count > fs->desc.nicfree) {
            /* A damaged chain block: free[] holds nicfree entries.  blk
             * stays on the list, so nothing of the chain is lost. */
            fs->fl.nfree = 1;
            return -EIO;
        }
        fs->fl.nfree = (uint16_t)count;
        for (int i = 0; i < fs->desc.nicfree; i++)
            fs->fl.free[i] = v7_get_daddr(fs, buf + v7_chain_free_off(fs) + fs->desc.daddr_wid * i);
        /* blk was the on-disk chain head; its contents (the next segment) are
         * now in the cache, and blk is about to become file data.  Commit the
         * allocator state *before* the caller overwrites blk, else a crash would
         * leave the on-disk chain naming a block full of file data -- the seed
         * of aliasing, not a leak.  One flush per NICFREE blocks, not per block. */
        if (v7fs_super_write(fs))
            return -EIO;
    }
    /* Zero the freshly-allocated block: V7's alloc() clrbuf()s it, and without
     * this the previous file's data leaks into a new file. */
    memset(z, 0, fs->desc.bsize);
    if (v7fs_write_block(fs, blk, z))
        return -EIO;
    if (fs->fl.tfree) fs->fl.tfree--;
    /* A block just left the free list; until the superblock is flushed the
     * on-disk free list still lists it as free.  Record that so write_inode can
     * flush first, closing the "free and referenced" aliasing window. */
    fs->fl_dirty = 1;
    filsys_instr_balloc(blk);
    *bno = blk;
    return 0;
}

/* v7fs_balloc proper: the block buffers on the heap, not the stack
 * (a kernel stack is small; see docs/openbsd-native-fs/). */
int v7fs_balloc(filsys_edition_t *fs, filsys_bno_t *bno)
{
    uint8_t *buf = filsys_alloc(FILSYS_AL_BLOCK, V7_MAXBSIZE, 0);
    uint8_t *z = filsys_alloc(FILSYS_AL_BLOCK, V7_MAXBSIZE, 0);
    if (!buf || !z) {
        filsys_free(FILSYS_AL_BLOCK, buf, V7_MAXBSIZE);
        filsys_free(FILSYS_AL_BLOCK, z, V7_MAXBSIZE);
        return -ENOMEM;
    }
    int r = v7fs_balloc_buf(fs, bno, buf, z);
    filsys_free(FILSYS_AL_BLOCK, buf, V7_MAXBSIZE);
    filsys_free(FILSYS_AL_BLOCK, z, V7_MAXBSIZE);
    return r;
}


/* Copy the in-core free-block cache into a walker's local array of `cap`
 * entries.  fs->fl.free holds only desc.nicfree entries (filsys_fl_alloc sizes
 * it per edition), so copy those and zero the rest: a copy of the whole local
 * array reads past the cache (50 entries for V7 against 946 for V9). */
static void copy_cache(filsys_bno_t *cur, size_t cap, const filsys_edition_t *fs) {
    size_t n = fs->desc.nicfree < cap ? fs->desc.nicfree : cap;
    memset(cur, 0, cap * sizeof *cur);
    if (fs->fl.free && n)
        memcpy(cur, fs->fl.free, n * sizeof *cur);
}
int v7fs_bfree(filsys_edition_t *fs, filsys_bno_t bno);

static int v7fs_bfree_buf(filsys_edition_t *fs, filsys_bno_t bno, uint8_t *buf)
{
    if (bno < v7_data_first(fs) || bno >= fs->fsize)
        return 0;   /* badblock: nothing to free */
    /* An empty list: the V7 family plants the 0 that ends the chain; Coherent's
     * bfree instead makes the block itself the last chain block, with a count
     * of 0, and counts it free (coh.386/fs2.c, bfree; balloc stops there). */
    if (fs->fl.nfree == 0 && !fs->desc.interleave) {
        fs->fl.nfree = 1;
        fs->fl.free[0] = 0;
    }
    if (fs->fl.nfree >= fs->desc.nicfree || fs->fl.nfree == 0) {
        memset(buf, 0, fs->desc.bsize);
        if (fs->desc.df_nfree_wid == 4)
            fs->desc.bo->put32(buf + 0, fs->fl.nfree);
        else
            fs->desc.bo->put16(buf + 0, fs->fl.nfree);
        for (int i = 0; i < fs->desc.nicfree; i++)
            v7_put_daddr(fs, buf + v7_chain_free_off(fs) + fs->desc.daddr_wid * i,
                         (uint32_t)fs->fl.free[i]);
        /* The dump block must reach disk before the cache is reset, else the
         * freed blocks are lost; and a failed dump must not fall through to
         * free[nfree++] with nfree == nicfree -- that overflows free[].  On a
         * failed dump, leak bno (salvage recovers it) rather than corrupt the
         * cache. */
        if (v7fs_write_block(fs, bno, buf) != 0)
            return -EIO;
        fs->fl.nfree = 0;
    }
    fs->fl.free[fs->fl.nfree++] = bno;
    fs->fl.tfree++;
    filsys_instr_bfree(bno);
    return 0;
}

/* v7fs_bfree proper: the block buffers on the heap, not the stack
 * (a kernel stack is small; see docs/openbsd-native-fs/). */
int v7fs_bfree(filsys_edition_t *fs, filsys_bno_t bno)
{
    uint8_t *buf = filsys_alloc(FILSYS_AL_BLOCK, V7_MAXBSIZE, 0);
    if (!buf) {
        return -ENOMEM;
    }
    int rc = v7fs_bfree_buf(fs, bno, buf);
    filsys_free(FILSYS_AL_BLOCK, buf, V7_MAXBSIZE);
    return rc;
}

/* A live inode: the edition's "allocated" bit is set if it has one (V6's
 * IALLOC -- a freed V6 inode keeps its stale mode bits but has IALLOC clear),
 * else the mode word is non-zero (V7/V8 free inodes read back as 0).  The
 * allocator and the free-inode counters must agree here, or an inode one side
 * treats as free is counted as used by the other. */
static int inode_live(const filsys_edition_t *fs, uint16_t mode) {
    return fs->desc.iallocated ? (mode & fs->desc.iallocated) != 0 : mode != 0;
}

int v7fs_ialloc(filsys_edition_t *fs, uint32_t *ino) {
    uint32_t maxino = v7_maxinode(fs);

    for (;;) {
        if (fs->fl.ninode > 0) {
            uint32_t cand = fs->fl.inode[--fs->fl.ninode];
            if (cand < 2 || cand > maxino)
                continue;   /* bad cache entry: skip */
            v7_inode_t ip;
            if (fs->desc.ops->inode->read_inode(fs, cand, &ip))
                return -EIO;   /* read error, not "in use": don't reclassify */
            if (inode_live(fs, ip.mode))
                continue;   /* was already allocated; look again */
            memset(&ip, 0, sizeof(ip));
            ip.ino = cand;
            /* On a failed write the number stays out of the cache: what
             * reached the disk is unknown, and a leaked inode is safer than a
             * live one handed out again. */
            int rc = fs->desc.ops->inode->write_inode(fs, cand, &ip);
            if (rc)
                return rc;
            if (fs->fl.tinode) fs->fl.tinode--;
            fs->fl_dirty = 1;   /* inode cache changed: flush before reference */
            filsys_instr_ialloc(cand);
            *ino = cand;
            return 0;
        }
        /* Refill the cache with a linear scan of the i-list. */
        fs->fl.ninode = 0;
        for (uint32_t in = 2; in <= maxino && fs->fl.ninode < fs->desc.nicinod; in++) {
            v7_inode_t ip;
            if (fs->desc.ops->inode->read_inode(fs, in, &ip))
                return -EIO;   /* a mid-scan read error must propagate, not truncate */
            if (!inode_live(fs, ip.mode))
                fs->fl.inode[fs->fl.ninode++] = (uint16_t)in;
        }
        if (fs->fl.ninode == 0)
            return -ENOSPC;
    }
}

void v7fs_ifree(filsys_edition_t *fs, uint32_t ino) {
    /* Counted whether or not the cache has room, as System V's ifree counts
     * (s_tinode++ before the NICINOD test): the inode is free either way.
     * Counting only cached ones left s_tinode short by one for every inode
     * freed into a full cache. */
    fs->fl.tinode++;
    filsys_instr_ifree(ino);
    if (fs->fl.ninode >= fs->desc.nicinod)
        return;   /* the kernel forgets it; ialloc's scan finds it again */
    fs->fl.inode[fs->fl.ninode++] = (uint16_t)ino;
}

/* Rebuild the free list from the block-usage map (icheck -s).  Returns the
 * number of free blocks, or -1 if the superblock could not be read.
 *
 * Coherent interleaves the free list so that sequential allocation walks
 * blocks around the cylinder: a logical block bn maps to the physical block
 * (bn/n)*n + maptab[bn%n], where maptab[i] = (i/ratio) + (i%ratio)*m and
 * ratio = n/m (s_m, s_n).  The free list and inode addresses store the
 * resulting physical (interleaved) numbers, so the read/write path uses them
 * directly -- no runtime mapping.
 *
 * V7 and 32V interleave too, differently (v7_icheck_edition, v7_icheck_order):
 * the free list is laid down as their icheck -s lays it, from s_m and s_n.
 * (This comment used to say that V7 and 32V have no interleave; their icheck.c
 * says otherwise, and a disk repaired natively showed it.) */
/* Whether block blk of the data band is free in the usage map. */
static int map_free(const filsys_edition_t *f, const filsys_chkctx_t *cx, filsys_bno_t blk)
{
    if (blk < f->isize || blk >= f->fsize)
        return 0;
    filsys_bno_t off = blk - f->isize;
    return off < cx->nblk && !(cx->bmap[off >> 3] & (uint8_t)(1u << (off & 7)));
}

/* V7 and 32V icheck -s (icheck.c, makefree): n = s_n (500 if out of range) and
 * m = s_m (3 if out of range) are written back; adr[] is the order in which the
 * blocks of each group of n are freed, every m-th going round; the groups are
 * walked from the end of the disk down, so that allocation, which takes the
 * last freed block first, runs up the disk at the spacing m.  The terminating
 * 0 that icheck frees first is v7fs_bfree's, and is not counted: icheck counts
 * it, which leaves s_tfree one too high. */
static uint32_t v7_icheck_order(filsys_edition_t *f, filsys_chkctx_t *cx)
{
    enum { MAXFN = 500 };
    uint32_t n = f->n, m = f->m;
    if (n < 1 || n > MAXFN)
        n = MAXFN;
    if (m < 1 || m > n)
        m = 3;
    f->n = (uint16_t)n;
    f->m = (uint16_t)m;
    /* On the heap: MAXFN words and flags are too much for a kernel stack. */
    char *flg = filsys_alloc(FILSYS_AL_SCRATCH, MAXFN, 1);
    uint32_t *adr = filsys_alloc(FILSYS_AL_SCRATCH, MAXFN * sizeof *adr, 0);
    if (!flg || !adr) {
        filsys_free(FILSYS_AL_SCRATCH, flg, MAXFN);
        filsys_free(FILSYS_AL_SCRATCH, adr, MAXFN * sizeof *adr);
        cx->errors++;
        return 0;
    }
    for (uint32_t j = 0, i = 0; j < n; j++) {
        while (flg[i])
            i = (i + 1) % n;
        adr[j] = i + 1;
        flg[i] = 1;
        i = (i + m) % n;
    }
    uint32_t nfree = 0;
    filsys_bno_t d = f->fsize - 1;
    while (filsys_mod(d, n))
        d++;
    /* icheck starts at fsize-1 rounded up to a multiple of n and frees only the
     * blocks below it: when fsize-1 is itself a multiple (always, with n = 1),
     * the last block of the filesystem is never freed.  It is freed here first,
     * so it is the last to be allocated, and every other block keeps icheck's
     * place in the chain. */
    if (d == f->fsize - 1 && map_free(f, cx, d)) {
        if (v7fs_bfree(f, d))
            cx->errors++;
        else
            nfree++;
    }
    for (; d > 0; d -= n)
        for (uint32_t i = 0; i < n; i++) {
            if (d < adr[i])
                continue;
            filsys_bno_t blk = d - adr[i];
            if (map_free(f, cx, blk)) {
                if (v7fs_bfree(f, blk))
                    cx->errors++;
                else
                    nfree++;
            }
        }
    filsys_free(FILSYS_AL_SCRATCH, flg, MAXFN);
    filsys_free(FILSYS_AL_SCRATCH, adr, MAXFN * sizeof *adr);
    return nfree;
}

/* System V fsck -s (UNIX PC 3.51 fsck.c, makefree; its mkfs.c bflist is the
 * same): the gap and cylinder size are s_dinfo[0] and [1] (fs->m, fs->n), in
 * 512-byte sectors; if the gap is 0 or more than the cylinder, or the cylinder
 * is 0 or more than MAXCYL (1000), fsck says "Default free list spacing
 * assumed" and uses 7 and 400, and writes back what it used.  Both are divided
 * into filesystem blocks.  Each cylinder's blocks are freed every gap-th going
 * round, the cylinders from the end of the disk down, so that allocation, which
 * takes the last freed block first, runs up the disk from the i-list. */
static uint32_t sysv_fsck_order(filsys_edition_t *f, filsys_chkctx_t *cx)
{
    enum { MAXCYL = 1000, STEPSIZE = 7, CYLSIZE = 400 };
    uint32_t step = f->m, cyl = f->n;
    if (step > cyl || step == 0 || cyl == 0 || cyl > MAXCYL) {
        step = STEPSIZE;
        cyl = CYLSIZE;
    }
    f->m = (uint16_t)step;
    f->n = (uint16_t)cyl;
    uint32_t per = f->desc.bsize / 512;
    step /= per;
    cyl /= per;
    if (cyl == 0)
        cyl = 1;
    /* On the heap: MAXCYL words and flags are too much for a kernel stack. */
    char *flg = filsys_alloc(FILSYS_AL_SCRATCH, MAXCYL, 1);
    uint32_t *adr = filsys_alloc(FILSYS_AL_SCRATCH, MAXCYL * sizeof *adr, 0);
    if (!flg || !adr) {
        filsys_free(FILSYS_AL_SCRATCH, flg, MAXCYL);
        filsys_free(FILSYS_AL_SCRATCH, adr, MAXCYL * sizeof *adr);
        cx->errors++;
        return 0;
    }
    for (uint32_t j = 0, i = 0; j < cyl; j++) {
        while (flg[i])
            i = (i + 1) % cyl;
        adr[j] = i + 1;
        flg[i] = 1;
        i = (i + step) % cyl;
    }
    uint32_t nfree = 0;
    filsys_bno_t base = filsys_div(f->fsize + cyl - 1, cyl) * cyl;   /* roundup(fmax, cyl) */
    for (; base > 0; base -= cyl)
        for (uint32_t i = 0; i < cyl; i++) {
            if (base < adr[i])
                continue;
            filsys_bno_t blk = base - adr[i];
            if (map_free(f, cx, blk)) {
                if (v7fs_bfree(f, blk))
                    cx->errors++;
                else
                    nfree++;
            }
        }
    filsys_free(FILSYS_AL_SCRATCH, flg, MAXCYL);
    filsys_free(FILSYS_AL_SCRATCH, adr, MAXCYL * sizeof *adr);
    return nfree;
}

filsys_bno_t v7fs_makefree(filsys_edition_t *fs, filsys_chkctx_t *cx);

static filsys_bno_t v7fs_makefree_buf(filsys_edition_t *fs, filsys_chkctx_t *cx, uint32_t *maptab)
{
    filsys_edition_t *f = fs;
    if (f->desc.freemap != V8_FREEMAP_LIST)
        return v8_makefree_bitmap(fs, cx);
    uint32_t m, n;
    if (f->desc.interleave) {
        m = f->m;
        n = f->n;
        if (n < 1 || n > V7_COH_MAXINTN || m < 1 || m > n || n % m != 0) {
            if (!fs->quiet) printf("invalid interleave factors in superblock (m=%u n=%u); defaulting\n", m, n);
            m = 1;
            n = 1;
        }
    } else {
        m = 1;
        n = 1;   /* V7/32V: no interleave */
    }

    uint32_t ratio = n / m;
    for (uint32_t i = 0; i < n; i++)
        maptab[i] = (i / ratio) + (i % ratio) * m;

    /* Interleave only within the data band, aligned to n blocks (phase6's
     * mapbot/maptop). */
    uint32_t mapbot = ((f->isize + n - 1) / n) * n;
    filsys_bno_t maptop = filsys_div(f->fsize, n) * n;

    /* v7fs_bfree increments f->fl.tfree as it goes, so reset the running totals
     * first -- otherwise the rebuilt count is added on top of the old one. */
    f->fl.nfree = 0;
    f->fl.ninode = 0;
    f->fl.tfree = 0;
    f->fl.tinode = 0;
    uint32_t nfree = 0;
    if (v7_icheck_edition(f)) {
        nfree = v7_icheck_order(f, cx);
    } else if (sysv_dinfo_edition(f)) {
        nfree = sysv_fsck_order(f, cx);
    } else {
        for (filsys_bno_t bn = f->isize; bn < f->fsize; bn++) {
            filsys_bno_t blk = bn;
            if (bn >= mapbot && bn < maptop)
                blk = filsys_div(bn, n) * n + maptab[filsys_mod(bn, n)];
            filsys_bno_t off = blk - f->isize;
            if (off >= cx->nblk)
                continue;   /* interleave stays within [isize, fsize), but be safe */
            if (!(cx->bmap[off >> 3] & (uint8_t)(1u << (off & 7)))) {
                if (v7fs_bfree(f, blk))
                    cx->errors++;
                else
                    nfree++;
            }
        }
    }
    /* The free-inode total is s_tinode, not the 50-entry cache: rebuild it from
     * the i-list so a salvage writes the true count rather than 0 (System III's
     * fsck reports a wrong s_tinode otherwise). */
    uint32_t maxino = v7_maxinode(f), used = 0;
    for (uint32_t ino = 1; ino <= maxino; ino++) {
        v7_inode_t ip;
        if (v7fs_read_inode(f, ino, &ip) == 0 && inode_live(f, ip.mode))
            used++;
    }
    f->fl.tinode = maxino - used;
    v7fs_super_write(f);   /* writes f->fl.tfree (= nfree) and f->fl.tinode */
    return nfree;
}

/* v7fs_makefree proper: the block buffers on the heap, not the stack
 * (a kernel stack is small; see docs/openbsd-native-fs/). */
filsys_bno_t v7fs_makefree(filsys_edition_t *fs, filsys_chkctx_t *cx)
{
    uint32_t *maptab = filsys_alloc(FILSYS_AL_SCRATCH, (V7_COH_MAXINTN) * sizeof(uint32_t), 0);
    if (!maptab) {
        filsys_free(FILSYS_AL_SCRATCH, maptab, (V7_COH_MAXINTN) * sizeof(uint32_t));
        cx->errors++;
        return 0;
    }
    filsys_bno_t r = v7fs_makefree_buf(fs, cx, maptab);
    filsys_free(FILSYS_AL_SCRATCH, maptab, (V7_COH_MAXINTN) * sizeof(uint32_t));
    return r;
}

/* Walk the free list exactly as alloc() would, marking free blocks into
 * cx->inode->bmap (a free block already used is a duplicate) and counting
 * free_blocks. */
void v7_walk_free(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_check_t *rep);

static void v7_walk_free_buf(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_check_t *rep, filsys_bno_t *cur, uint8_t *blk)
{
    filsys_edition_t *f = fs;
    if (f->desc.freemap != V8_FREEMAP_LIST) {
        v8_walk_free_bitmap(fs, cx, rep);
        return;
    }
    uint8_t *seen = filsys_alloc(FILSYS_AL_SCRATCH, f->fsize ? f->fsize : 1, 1);
    if (!seen)
        return;
    uint32_t n = f->fl.nfree;
    copy_cache(cur, V8_NICFREE_LARGE, f);
    uint32_t guard = 0;
    while (n > 0) {
        filsys_bno_t bno = cur[--n];
        if (bno == 0)
            break;                       /* sentinel: end of chain */
        if (bno < v7_data_first(f) || bno >= f->fsize) {
            if (!fs->quiet) printf("free block %llu out of range [%llu,%llu)\n", bno, v7_data_first(f), f->fsize);
            rep->errors++;
            break;
        }
        if (seen[bno]) {
            if (!fs->quiet) printf("free block %llu listed twice (cycle?)\n", bno);
            rep->errors++;
            break;
        }
        seen[bno] = 1;
        filsys_bno_t off = bno - v7_data_first(f);
        uint8_t m = (uint8_t)(1u << (off & 7));
        if (cx->bmap[off >> 3] & m) {
            if (!fs->quiet) printf("block %llu dup; free-list\n", bno);
            cx->dup_blocks++;
            rep->errors++;
        } else {
            cx->bmap[off >> 3] |= m;
            rep->free_blocks++;   /* a duplicate is used, not free */
        }
        if (++guard > f->fsize + f->desc.nicfree) {
            if (!fs->quiet) printf("free list does not terminate\n");
            rep->errors++;
            break;
        }
        if (n == 0) {
            if (v7fs_read_block(f, bno, blk)) {
                if (!fs->quiet) printf("cannot read free-list block %llu\n", bno);
                rep->errors++;
                break;
            }
            n = f->desc.df_nfree_wid == 4 ? f->desc.bo->get32(blk) : f->desc.bo->get16(blk);
            if (n > f->desc.nicfree) {
                if (!fs->quiet) printf("free-list block %llu has bad count %u\n", bno, n);
                rep->errors++;
                break;
            }
            for (int i = 0; i < f->desc.nicfree; i++)
                cur[i] = v7_get_daddr(f, blk + v7_chain_free_off(f) + f->desc.daddr_wid * i);
        }
    }
    filsys_free(FILSYS_AL_SCRATCH, seen, f->fsize ? f->fsize : 1);
}

/* v7_walk_free proper: the block buffers on the heap, not the stack
 * (a kernel stack is small; see docs/openbsd-native-fs/). */
void v7_walk_free(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_check_t *rep)
{
    filsys_bno_t *cur = filsys_alloc(FILSYS_AL_SCRATCH, (V8_NICFREE_LARGE) * sizeof *cur, 0);
    uint8_t *blk = filsys_alloc(FILSYS_AL_BLOCK, V7_MAXBSIZE, 0);
    if (!cur || !blk) {
        filsys_free(FILSYS_AL_SCRATCH, cur, (V8_NICFREE_LARGE) * sizeof *cur);
        filsys_free(FILSYS_AL_BLOCK, blk, V7_MAXBSIZE);
        rep->errors++;
        return;
    }
    v7_walk_free_buf(fs, cx, rep, cur, blk);
    filsys_free(FILSYS_AL_SCRATCH, cur, (V8_NICFREE_LARGE) * sizeof *cur);
    filsys_free(FILSYS_AL_BLOCK, blk, V7_MAXBSIZE);
}

void v7_count_free(filsys_edition_t *fs, filsys_bno_t *nblk, uint32_t *nino);

static void v7_count_free_buf(filsys_edition_t *fs, filsys_bno_t *nblk, uint32_t *nino, filsys_bno_t *cur, uint8_t *blk)
{
    uint32_t n = fs->fl.nfree;
    copy_cache(cur, V8_NICFREE_LARGE, fs);
    filsys_bno_t blocks = 0, guard = 0;
    while (n > 0) {
        filsys_bno_t bno = cur[--n];
        if (bno == 0)
            break;                       /* sentinel: end of chain */
        blocks++;
        if (n == 0) {
            if (v7fs_read_block(fs, bno, blk))
                break;
            n = fs->desc.df_nfree_wid == 4 ? fs->desc.bo->get32(blk) : fs->desc.bo->get16(blk);
            if (n > fs->desc.nicfree)
                break;
            for (int i = 0; i < fs->desc.nicfree; i++)
                cur[i] = v7_get_daddr(fs, blk + v7_chain_free_off(fs) + fs->desc.daddr_wid * i);
        }
        if (++guard > fs->fsize + fs->desc.nicfree)
            break;
    }
    *nblk = blocks;

    uint32_t maxino = v7_maxinode(fs), used = 0;
    for (uint32_t ino = 1; ino <= maxino; ino++) {
        v7_inode_t ip;
        if (v7fs_read_inode(fs, ino, &ip) == 0 && inode_live(fs, ip.mode))
            used++;
    }
    *nino = maxino - used;
}

/* v7_count_free proper: the block buffers on the heap, not the stack
 * (a kernel stack is small; see docs/openbsd-native-fs/). */
void v7_count_free(filsys_edition_t *fs, filsys_bno_t *nblk, uint32_t *nino)
{
    filsys_bno_t *cur = filsys_alloc(FILSYS_AL_SCRATCH, (V8_NICFREE_LARGE) * sizeof *cur, 0);
    uint8_t *blk = filsys_alloc(FILSYS_AL_BLOCK, V7_MAXBSIZE, 0);
    if (!cur || !blk) {
        filsys_free(FILSYS_AL_SCRATCH, cur, (V8_NICFREE_LARGE) * sizeof *cur);
        filsys_free(FILSYS_AL_BLOCK, blk, V7_MAXBSIZE);
        *nblk = 0;
        *nino = 0;
        return;
    }
    v7_count_free_buf(fs, nblk, nino, cur, blk);
    filsys_free(FILSYS_AL_SCRATCH, cur, (V8_NICFREE_LARGE) * sizeof *cur);
    filsys_free(FILSYS_AL_BLOCK, blk, V7_MAXBSIZE);
}

void v6_count_free(filsys_edition_t *fs, filsys_bno_t *nblk, uint32_t *nino) {
    uint32_t n = fs->fl.nfree;
    filsys_bno_t *cur = filsys_alloc(FILSYS_AL_SCRATCH, V6_NICFREE * sizeof *cur, 0);
    if (cur)
        copy_cache(cur, V6_NICFREE, fs);
    filsys_bno_t blocks = 0, guard = 0;
    uint16_t (*get16)(const uint8_t *) = fs->desc.bo->get16;
    uint8_t *blk = filsys_alloc(FILSYS_AL_BLOCK, V6_BSIZE, 0);
    while (cur && blk && n > 0) {
        filsys_bno_t bno = cur[--n];
        if (bno == 0)
            break;
        blocks++;
        if (n == 0) {
            if (v7fs_read_block(fs, bno, blk))
                break;
            n = get16(blk + 0);
            if (n > fs->desc.nicfree)
                break;                       /* a damaged chain block */
            for (int i = 0; i < fs->desc.nicfree; i++)
                cur[i] = get16(blk + 2 + 2 * i);
        }
        if (++guard > fs->fsize + fs->desc.nicfree)
            break;
    }
    *nblk = blocks;
    if (blk)
        filsys_free(FILSYS_AL_BLOCK, blk, V6_BSIZE);
    if (cur)
        filsys_free(FILSYS_AL_SCRATCH, cur, V6_NICFREE * sizeof *cur);

    uint32_t maxino = v6_maxino(fs->isize), used = 0;
    for (uint32_t ino = 1; ino <= maxino; ino++) {
        v7_inode_t ip;
        if (v6_read_inode(fs, ino, &ip) == 0 && inode_live(fs, ip.mode))
            used++;
    }
    *nino = maxino - used;
}

