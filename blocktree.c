/* blocktree.c - the shared block-map tree walk and truncate path.
 *
 * Every edition's inode addresses resolve through the same two things: the
 * slot topology (filsys_slot_level in v7fs.h -- ndaddr direct slots, or the
 * ILARG large-file reinterpretation) and the indirect-entry codec (the
 * descriptor's ind_get/ind_put, defaulting to v7_ind_get).  This file is the
 * single place that walks a file's blocks -- to mark them (fsck), to free them
 * (truncate), or to free only a tail (truncate past a byte offset) -- so the
 * per-backend mark_tree/tloop/itrunc bodies collapse into it.
 *
 * SPDX-License-Identifier: ISC
 */
#include "filsys_sys.h"

#include "v7fs.h"
#include "filsys_ops.h"
#include "instrument.h"

/* The indirect-entry codec: the descriptor's override (PDP-7's 18-bit word) or
 * the daddr_wid-based default (2-byte V6/V1, 4-byte V7/BSD). */
static inline filsys_bno_t ind_get(const filsys_edition_t *fs, const uint8_t *buf, uint32_t i) {
    return fs->desc.ind_get ? fs->desc.ind_get(fs, buf, i) : v7_ind_get(fs, buf, i);
}
static inline void ind_put(const filsys_edition_t *fs, uint8_t *buf, uint32_t i, filsys_bno_t v) {
    if (fs->desc.ind_put) fs->desc.ind_put(fs, buf, i, v);
    else v7_ind_put(fs, buf, i, v);
}

/* True if the inode can carry data blocks (regular/dir/symlink), false for a
 * device inode whose addr[0] is a device number rather than a block. */
static int is_data_inode(const filsys_edition_t *fs, const filsys_inode_t *ip) {
    if (fs->desc.is_device)                      /* V1/PDP-7: device by inode/flag */
        return !fs->desc.is_device(fs, ip);
    uint32_t t = ip->mode & fs->desc.ifmt;
    return t == fs->desc.ifreg || t == fs->desc.ifdir || (fs->desc.iflnk && t == fs->desc.iflnk);
}

/* Mark one data block as accounted-for.  Returns 0 on a first claim, 1 for an
 * out-of-range (bad) block, 2 for a duplicate (already claimed).  Inode 1 is
 * the V7 bad-block inode (fs->badino): its addresses record gone-bad i-list
 * blocks, so a reference into the i-list region is a record, not an error. */
/* The same for a run of `n` units starting at `bno`: the fragments of a block
 * where the format has them, else one block. */
static int mark_run(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_bno_t bno,
                    uint32_t n)
{
    if (bno == 0)
        return 0;
    filsys_bno_t dstart = fs->desc.ops->data_start(fs);
    filsys_bno_t dend   = fs->desc.ops->data_end(fs);
    uint32_t full = fs->desc.ops->block_units
                        ? fs->desc.ops->block_units(fs, NULL, 0) : 1;
    if (bno < dstart || bno >= dend || n > dend - bno ||
        (full > 1 && filsys_mod(bno, full) + n > full)) {
        if (fs->desc.badino && cx->ino == fs->desc.badino && bno >= 2 && bno < dstart)
            return 0;   /* bad-block record: a gone-bad i-list block */
        filsys_say(fs, "block %llu bad; inode=%u\n", bno, cx->ino);
        cx->bad_blocks++;
        cx->errors++;
        return 1;
    }
    for (filsys_bno_t d = bno - dstart, end = d + n; d < end; d++) {
        uint8_t m = (uint8_t)(1u << (d & 7));
        if (cx->bmap[d >> 3] & m) {
            if (fs->quiet)
                ;
            else if (cx->owner)
                filsys_say(fs, "block %llu dup; inode=%u (owner %u)\n", bno, cx->ino,
                               cx->owner[d]);
            else
                filsys_say(fs, "block %llu dup; inode=%u\n", bno, cx->ino);
            cx->dup_blocks++;
            cx->errors++;
            return 2;
        }
        cx->bmap[d >> 3] |= m;
        if (cx->owner)
            cx->owner[d] = cx->ino;
        cx->used_blocks++;
    }
    return 0;
}

int filsys_mark_run(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_bno_t bno, uint32_t n)
{
    return mark_run(fs, cx, bno, n);
}

int filsys_mark_block(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_bno_t bno)
{
    return mark_run(fs, cx, bno, fs->desc.ops->block_units
                                     ? fs->desc.ops->block_units(fs, NULL, 0) : 1);
}

/* Mark an indirect block and everything beneath it.  level 0 = single indirect,
 * 1 = double, 2 = triple.  A duplicate indirect block is not chased: its
 * children were already claimed by the first reference, so re-walking them
 * would only cascade spurious "dup" reports (BSD fsck's phase 1). */
void filsys_mark_tree(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_bno_t blk, int level);

static void filsys_mark_tree_buf(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_bno_t blk, int level, uint8_t *buf)
{
    if (blk == 0)
        return;
    if (filsys_mark_block(fs, cx, blk) != 0)
        return;                       /* bad or duplicate: don't chase it */
    if (fs->desc.ops->read_block(fs, blk, buf)) {
        filsys_say(fs, "cannot read indirect block %llu\n", blk);
        cx->errors++;
        return;
    }
    for (uint32_t i = 0; i < fs->desc.nindir; i++) {
        filsys_bno_t nb = ind_get(fs, buf, i);
        if (nb == 0)
            continue;
        if (level > 0)
            filsys_mark_tree(fs, cx, nb, level - 1);
        else
            filsys_mark_block(fs, cx, nb);
    }
}

/* filsys_mark_tree proper: the block buffers on the heap, not the stack
 * (a kernel stack is small; see docs/native-drivers.md). */
void filsys_mark_tree(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_bno_t blk, int level)
{
    size_t bufsz = filsys_bufsize(fs);
    uint8_t *buf = filsys_alloc(FILSYS_AL_BLOCK, bufsz, 0);
    if (!buf) {
        filsys_free(FILSYS_AL_BLOCK, buf, bufsz);
        cx->errors++;
        return;
    }
    filsys_mark_tree_buf(fs, cx, blk, level, buf);
    filsys_free(FILSYS_AL_BLOCK, buf, bufsz);
}

/* Mark every block referenced by an inode. */
void filsys_mark_blocks(filsys_edition_t *fs, const filsys_inode_t *ip, uint32_t ino,
                        filsys_chkctx_t *cx)
{
    (void)ino;   /* the driver set cx->ino */
    for (int i = 0; i < fs->desc.niaddr; i++) {
        filsys_bno_t a = ip->addr[i];
        if (a == 0)
            continue;
        int level = filsys_slot_level(fs, ip->mode, i);
        if (level < 0 && fs->desc.ops->block_units)
            mark_run(fs, cx, a, fs->desc.ops->block_units(fs, ip, (filsys_bno_t)i));
        else if (level < 0)
            filsys_mark_block(fs, cx, a);
        else
            filsys_mark_tree(fs, cx, a, level);
    }
    if (fs->desc.ops->inode->mark_extra)
        (void)fs->desc.ops->inode->mark_extra(fs, ip, cx);
}

/* A growable list of block numbers, so a truncate can *collect* the blocks it
 * removes instead of freeing them inline.  The caller persists the unlinked
 * inode (write_inode) first, then filsys_blklist_drain frees the blocks; this
 * closes the window where a block sits on the free list *and* is still
 * referenced by the on-disk inode (aliasing, which nothing repairs).  On a
 * failed truncate the caller discards the list instead, so the blocks leak --
 * recoverable by fsck -- rather than being freed while the inode still points
 * at them. */
struct filsys_blklist {
    filsys_bno_t *blk;
    size_t n, cap;
    /* Runs of fragments, freed by the inode ops' free_run.  A truncate leaves
     * at most two: a tail it drops and a block it cuts to make the new one. */
    struct {
        filsys_bno_t bno;
        uint32_t n;
        uint8_t whole;   /* all of a file's block: no longer owned */
    } run[2];
    unsigned nrun;
};

filsys_blklist_t *filsys_blklist_new(void)
{
    filsys_blklist_t *b = filsys_alloc(FILSYS_AL_BLKLIST, sizeof *b, 0);
    if (b) {
        b->blk = NULL;
        b->n = b->cap = 0;
        b->nrun = 0;
    }
    return b;
}

int filsys_blklist_run(filsys_blklist_t *b, filsys_bno_t bno, uint32_t n, int whole)
{
    if (b->nrun == sizeof b->run / sizeof b->run[0])
        return -EIO;
    b->run[b->nrun].bno = bno;
    b->run[b->nrun].n = n;
    b->run[b->nrun++].whole = whole != 0;
    return 0;
}

static int blklist_push(filsys_blklist_t *b, filsys_bno_t bno)
{
    if (b->n == b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 128;
        /* alloc-copy-free, not realloc: the kernel has no realloc, and on a
         * failed alloc the old array stays valid and we return -ENOMEM (the
         * same contract realloc returning NULL gave). */
        filsys_bno_t *nb = filsys_alloc(FILSYS_AL_BLKLIST, ncap * sizeof *nb, 0);
        if (!nb)
            return -ENOMEM;
        if (b->blk)
            memcpy(nb, b->blk, b->n * sizeof *nb);
        filsys_free(FILSYS_AL_BLKLIST, b->blk, b->cap * sizeof *b->blk);
        b->blk = nb;
        b->cap = ncap;
    }
    b->blk[b->n++] = bno;
    return 0;
}

/* Free every collected block, then the list itself.  A block that cannot be
 * freed is leaked (fsck -s recovers it), the rest are still freed, and the
 * first error is returned. */
int filsys_blklist_drain(filsys_edition_t *fs, filsys_blklist_t *b)
{
    if (!b)
        return 0;
    int rc = 0;
    for (size_t i = 0; i < b->n; i++) {
        int r = fs->desc.alloc->bfree(fs, b->blk[i]);
        if (!rc)
            rc = r;
    }
    for (unsigned i = 0; i < b->nrun; i++) {
        int r = fs->desc.ops->inode->free_run(fs, b->run[i].bno, b->run[i].n);
        if (!rc)
            rc = r;
    }
    filsys_free(FILSYS_AL_BLKLIST, b->blk, b->cap * sizeof *b->blk);
    filsys_free(FILSYS_AL_BLKLIST, b, sizeof *b);
    return rc;
}

/* Mark every collected block released (owned -> allocated-unassigned) for the
 * ownership table, before the blocks return to the free list.  The caller must
 * have persisted the cleared/shrunk inode first: if a block is still owned by a
 * live inode when filsys_blklist_drain bfree's it, that is the aliasing the
 * table exists to catch. */
void filsys_blklist_release(filsys_blklist_t *b)
{
    if (!b)
        return;
    for (size_t i = 0; i < b->n; i++)
        filsys_instr_release(b->blk[i]);
    for (unsigned i = 0; i < b->nrun; i++)
        if (b->run[i].whole)
            filsys_instr_release(b->run[i].bno);
}

/* Free the list without freeing the blocks it names (the truncate failed before
 * the inode was persisted, so the blocks must stay referenced). */
void filsys_blklist_discard(filsys_blklist_t *b)
{
    if (!b)
        return;
    filsys_free(FILSYS_AL_BLKLIST, b->blk, b->cap * sizeof *b->blk);
    filsys_free(FILSYS_AL_BLKLIST, b, sizeof *b);
}

/* Collect an indirect subtree into *b: the children first, the block itself
 * last.  The whole subtree is going away, so its entries are not rewritten. */
static int collect_subtree(filsys_edition_t *fs, filsys_bno_t blk, int level, filsys_blklist_t *b);

static int collect_subtree_buf(filsys_edition_t *fs, filsys_bno_t blk, int level, filsys_blklist_t *b, uint8_t *buf)
{
    if (blk == 0)
        return 0;
    if (fs->desc.ops->read_block(fs, blk, buf))
        return -EIO;
    for (uint32_t i = 0; i < fs->desc.nindir; i++) {
        filsys_bno_t nb = ind_get(fs, buf, i);
        if (nb == 0)
            continue;
        if (level > 0) {
            if (collect_subtree(fs, nb, level - 1, b))
                return -EIO;
        } else if (blklist_push(b, nb)) {
            return -ENOMEM;
        }
    }
    return blklist_push(b, blk);
}

/* collect_subtree proper: the block buffers on the heap, not the stack
 * (a kernel stack is small; see docs/native-drivers.md). */
static int collect_subtree(filsys_edition_t *fs, filsys_bno_t blk, int level, filsys_blklist_t *b)
{
    size_t bufsz = filsys_bufsize(fs);
    uint8_t *buf = filsys_alloc(FILSYS_AL_BLOCK, bufsz, 0);
    if (!buf) {
        filsys_free(FILSYS_AL_BLOCK, buf, bufsz);
        return -ENOMEM;
    }
    int r = collect_subtree_buf(fs, blk, level, b, buf);
    filsys_free(FILSYS_AL_BLOCK, buf, bufsz);
    return r;
}

/* Collect the leaf blocks at indices [skip, ...) of the subtree rooted at `blk`
 * (which has `level` levels of indirection below it), zeroing the dropped
 * entries and writing them back *before* returning, so the block's on-disk
 * entry list stops referencing the collected children before any of them are
 * freed.  Only called for a partial (skip > 0) truncate, so the block itself is
 * always kept. */
static int collect_subtree_from(filsys_edition_t *fs, filsys_bno_t blk, int level,
                                filsys_bno_t skip, filsys_blklist_t *b);

static int collect_subtree_from_buf(filsys_edition_t *fs, filsys_bno_t blk, int level,
                                filsys_bno_t skip, filsys_blklist_t *b, uint8_t *buf)
{
    if (fs->desc.ops->read_block(fs, blk, buf))
        return -EIO;
    uint32_t sub = 1;
    for (int l = 0; l < level; l++)
        sub *= fs->desc.nindir;               /* leaves per entry */
    uint32_t se = (uint32_t)filsys_div(skip, sub); /* whole entries to keep */
    filsys_bno_t sp = filsys_mod(skip, sub);        /* partial skip within entry se */
    for (uint32_t i = 0; i < fs->desc.nindir; i++) {
        filsys_bno_t nb = ind_get(fs, buf, i);
        if (nb == 0)
            continue;
        if (i < se)
            continue;                    /* whole entry kept */
        if (i == se && sp > 0) {
            if (collect_subtree_from(fs, nb, level - 1, sp, b))
                return -EIO;             /* partial: entry kept */
        } else {
            if (level == 0) {
                if (blklist_push(b, nb))
                    return -ENOMEM;
            } else if (collect_subtree(fs, nb, level - 1, b)) {
                return -EIO;
            }
            ind_put(fs, buf, i, 0);      /* drop the collected entry */
        }
    }
    return fs->desc.ops->write_block(fs, blk, buf);  /* persist dropped entries */
}

/* collect_subtree_from proper: the block buffers on the heap, not the stack
 * (a kernel stack is small; see docs/native-drivers.md). */
static int collect_subtree_from(filsys_edition_t *fs, filsys_bno_t blk, int level,
                                filsys_bno_t skip, filsys_blklist_t *b)
{
    size_t bufsz = filsys_bufsize(fs);
    uint8_t *buf = filsys_alloc(FILSYS_AL_BLOCK, bufsz, 0);
    if (!buf) {
        filsys_free(FILSYS_AL_BLOCK, buf, bufsz);
        return -ENOMEM;
    }
    int r = collect_subtree_from_buf(fs, blk, level, skip, b, buf);
    filsys_free(FILSYS_AL_BLOCK, buf, bufsz);
    return r;
}

/* The number of logical blocks a slot at `level` covers (level 0 = single =
 * nindir, 1 = nindir^2, ...); direct slots are handled by the caller. */
static uint64_t slot_span(const filsys_edition_t *fs, int level)
{
    uint64_t span = 1;
    for (int l = 0; l <= level; l++)
        span *= fs->desc.nindir;
    return span;
}

/* Allocator state before reference, for an indirect block: a block allocated
 * since the last flush is still listed free on disk, so the indirect block that
 * names it must not reach disk first, or a crash between the two leaves the
 * block both free and in use (and the next allocation hands it out again).
 * write_inode keeps the same rule for the inode's own slots. */
static int ind_write(filsys_edition_t *fs, filsys_bno_t blk, const uint8_t *buf) {
    if (fs->fl_dirty && fs->desc.alloc->sync) {
        int rc = fs->desc.alloc->sync(fs);
        if (rc)
            return rc;
    }
    return fs->desc.ops->write_block(fs, blk, buf) ? -EIO : 0;
}

/* Generic indirect-chain walk: follow `slot` down `levels` levels of
 * indirection to the entry named by indices[0..levels-1] (top level first),
 * allocating indirect blocks and the final data block on `create`.  This is the
 * read/write path's one indirect walk, parameterised by the descriptor codec
 * (ind_get/ind_put) and allocator (fs->alloc->balloc), mirroring how the
 * check/truncate path walks through ind_get. */
static int bmap_ind_follow(filsys_edition_t *fs, uint32_t ino, filsys_bno_t lbn,
                           filsys_bno_t *slot, int levels,
                           const uint32_t *indices, int create, filsys_bno_t *out)
{
    uint8_t *buf = filsys_scratch(fs, SC_BMAP_IND_FOLLOW_BUF, filsys_bufsize(fs));
    if (!buf)
        return -ENOMEM;

    filsys_bno_t blk = *slot;
    for (int L = 0; L < levels; L++) {
        if (blk == 0) {
            if (!create) {
                *out = 0;
                return 0;
            }
            int rc = fs->desc.alloc->balloc(fs, &blk);   /* balloc zeroes the block */
            if (rc)
                return rc;   /* -EIO (barrier commit) or -ENOSPC */
            *slot = blk;
            filsys_instr_assign(ino, lbn, blk, 2);   /* indirect block */
        }
        if (fs->desc.ops->read_block(fs, blk, buf))
            return -EIO;
        filsys_bno_t next = ind_get(fs, buf, indices[L]);

        if (L == levels - 1) {
            if (next == 0 && create) {
                int rc = fs->desc.alloc->balloc(fs, &next);
                if (rc)
                    return rc;   /* -EIO (barrier commit) or -ENOSPC */
                ind_put(fs, buf, indices[L], next);
                if ((rc = ind_write(fs, blk, buf)) != 0)
                    return rc;
                filsys_instr_assign(ino, lbn, next, 1);   /* data block */
            }
            *out = next;
            return 0;
        }
        if (next == 0) {
            if (!create) {
                *out = 0;
                return 0;
            }
            int rc = fs->desc.alloc->balloc(fs, &next);   /* balloc zeroes the block */
            if (rc)
                return rc;   /* -EIO (barrier commit) or -ENOSPC */
            ind_put(fs, buf, indices[L], next);
            if ((rc = ind_write(fs, blk, buf)) != 0)
                return rc;
            filsys_instr_assign(ino, lbn, next, 2);   /* indirect block */
        }
        blk = next;
    }
    return -EIO;   /* unreachable */
}

/* Map a logical block number to a physical block, allocating on `create`.  This
 * replaces the four per-backend bmaps (v7fs_bmap / v6_bmap / v1fs_bmap /
 * p7fs_bmap): the slot topology is filsys_slot_level (ndaddr direct slots, or
 * the ILARG large-file reinterpretation), the entry width is ind_get/ind_put,
 * and the allocation is fs->alloc->balloc. */
int filsys_bmap(filsys_edition_t *fs, filsys_inode_t *ip, filsys_bno_t lbn, int create,
                filsys_bno_t *bno)
{
    uint8_t *buf = filsys_scratch(fs, SC_BMAP_BUF, filsys_bufsize(fs));
    if (!buf)
        return -ENOMEM;

    /* Small-to-large promotion (V6/V1/PDP-7): a write past the direct slots moves
     * the direct addresses into the first indirect block and sets the ILARG bit,
     * reinterpreting the slots as large_single/large_double indirect slots. */
    if (fs->desc.ilarg_mask && !(ip->mode & fs->desc.ilarg_mask) && create &&
        lbn >= (uint32_t)fs->desc.ndaddr) {
        filsys_bno_t iblk;
        int rc = fs->desc.alloc->balloc(fs, &iblk);
        if (rc)
            return rc;
        memset(buf, 0, filsys_bufsize(fs));   /* full container buffer (PDP-7's word block > bsize) */
        for (int i = 0; i < fs->desc.ndaddr; i++)
            ind_put(fs, buf, i, ip->addr[i]);
        if (fs->desc.ops->write_block(fs, iblk, buf))
            return -EIO;
        for (int i = 0; i < fs->desc.ndaddr; i++)
            ip->addr[i] = 0;
        ip->addr[0] = iblk;
        ip->mode |= fs->desc.ilarg_mask;
        filsys_instr_assign(ip->ino, lbn, iblk, 2);   /* indirect block */
    }

    /* Walk the address slots to find the one lbn falls in. */
    uint64_t base = 0;
    for (int slot = 0; slot < fs->desc.niaddr; slot++) {
        int level = filsys_slot_level(fs, ip->mode, slot);
        uint64_t span = (level < 0) ? 1u : slot_span(fs, level);
        if (lbn < base + span) {
            filsys_bno_t r = lbn - base;
            if (level < 0) {
                /* direct block */
                filsys_bno_t nb = ip->addr[slot];
                if (nb == 0 && create) {
                    int rc = fs->desc.alloc->balloc(fs, &nb);
                    if (rc)
                        return rc;   /* -EIO (barrier commit) or -ENOSPC */
                    ip->addr[slot] = nb;
                    filsys_instr_assign(ip->ino, lbn, nb, 1);   /* direct data block */
                }
                *bno = nb;
                return 0;
            }
            /* indirect: the per-level indices from r (top level first) */
            uint32_t idx[3];
            for (int l = 0; l <= level; l++) {
                uint32_t div = 1;
                for (int d = 0; d < level - l; d++)
                    div *= fs->desc.nindir;
                idx[l] = filsys_mod(filsys_div(r, div), fs->desc.nindir);
            }
            return bmap_ind_follow(fs, ip->ino, lbn, &ip->addr[slot], level + 1,
                                   idx, create, bno);
        }
        base += span;
    }
    *bno = 0;
    return create ? -EFBIG : 0;
}

/* filsys_seek_data below the indirect block `blk`, whose entries each cover
 * `span` blocks and whose first covers `base`.  buf holds a block for this
 * level and each below it; the recursion is `level` deep, three at most. */
static int seek_tree(filsys_edition_t *fs, filsys_bno_t blk, int level,
                     filsys_bno_t base, uint64_t span, filsys_bno_t lbn,
                     filsys_bno_t end, uint8_t *buf, filsys_bno_t *at)
{
    if (fs->desc.ops->read_block(fs, blk, buf)) {
        *at = base + span * fs->desc.nindir;
        return -EIO;
    }
    uint32_t i = lbn > base ? (uint32_t)filsys_div(lbn - base, (uint32_t)span) : 0;
    for (; i < fs->desc.nindir; i++) {
        filsys_bno_t first = base + span * i;
        if (first >= end)
            break;
        filsys_bno_t nb = ind_get(fs, buf, i);
        if (nb == 0)
            continue;
        if (level == 0) {
            *at = first;
            return 1;
        }
        int r = seek_tree(fs, nb, level - 1, first,
                          filsys_div(span, fs->desc.nindir), lbn, end,
                          buf + filsys_bufsize(fs), at);
        if (r)
            return r;
    }
    return 0;
}

int filsys_seek_data(filsys_edition_t *fs, const filsys_inode_t *ip, filsys_bno_t lbn,
                     filsys_bno_t end, filsys_bno_t *at)
{
    uint8_t *buf = filsys_scratch(fs, SC_SEEK_DATA_BUF, 3 * filsys_bufsize(fs));
    if (!buf)
        return -ENOMEM;
    uint64_t base = 0;
    for (int slot = 0; slot < fs->desc.niaddr && base < end; slot++) {
        int level = filsys_slot_level(fs, ip->mode, slot);
        uint64_t span = level < 0 ? 1u : slot_span(fs, level);
        if (lbn < base + span && ip->addr[slot]) {
            if (level < 0) {
                *at = base;
                return 1;
            }
            int r = seek_tree(fs, ip->addr[slot], level, base,
                              filsys_div(span, fs->desc.nindir), lbn, end, buf, at);
            if (r)
                return r;
        }
        base += span;
    }
    return 0;
}

/* Collect every block of an inode (truncate to length 0) into *b.  The caller
 * persists the inode (now with a zeroed addr[]), then filsys_blklist_drain. */
int filsys_itrunc(filsys_edition_t *fs, filsys_inode_t *ip, filsys_blklist_t *b)
{
    if (!is_data_inode(fs, ip))
        return 0;
    if (fs->desc.ops->inode->drop_tail) {
        int rc = fs->desc.ops->inode->drop_tail(fs, ip, 0, b);
        if (rc)
            return rc;
    }
    for (int i = fs->desc.niaddr - 1; i >= 0; i--) {
        filsys_bno_t bn = ip->addr[i];
        if (bn == 0)
            continue;
        ip->addr[i] = 0;
        int level = filsys_slot_level(fs, ip->mode, i);
        if (level < 0) {
            if (blklist_push(b, bn))
                return -ENOMEM;
        } else if (collect_subtree(fs, bn, level, b)) {
            return -EIO;
        }
    }
    ip->size = 0;
    return 0;
}

/* Collect blocks [first_blk, ...) only, leaving the first first_blk blocks in
 * place; first_blk == 0 is equivalent to filsys_itrunc (except that the inode's
 * size is left to the caller). */
int filsys_itrunc_from(filsys_edition_t *fs, filsys_inode_t *ip, filsys_bno_t first_blk,
                       filsys_blklist_t *b)
{
    if (fs->desc.ops->inode->drop_tail && is_data_inode(fs, ip)) {
        int rc = fs->desc.ops->inode->drop_tail(fs, ip, first_blk, b);
        if (rc)
            return rc;
    }
    filsys_bno_t lbn = 0;
    for (int i = 0; i < fs->desc.niaddr; i++) {
        int level = filsys_slot_level(fs, ip->mode, i);
        uint64_t span = (level < 0) ? 1u : slot_span(fs, level);
        filsys_bno_t a = ip->addr[i];
        if (lbn + span <= first_blk) {   /* entirely kept */
            lbn += span;
            continue;
        }
        if (a == 0) {                    /* a hole past the boundary */
            lbn += span;
            continue;
        }
        if (level < 0) {                 /* direct block past first_blk */
            if (blklist_push(b, a))
                return -ENOMEM;
            ip->addr[i] = 0;
        } else if (lbn >= first_blk) {   /* whole subtree past first_blk */
            if (collect_subtree(fs, a, level, b))
                return -EIO;
            ip->addr[i] = 0;
        } else {                         /* straddles first_blk */
            if (collect_subtree_from(fs, a, level, first_blk - lbn, b))
                return -EIO;
        }
        lbn += span;
    }
    return 0;
}

/* ---- st_blocks counting (the allocated_blocks op) --------------------------
 *
 * The count of allocated data + indirect blocks, for st_blocks: a zero address
 * is a hole and contributes nothing.  This is the third walk over the same
 * structure mark and truncate share, so it goes through the descriptor codec
 * (ind_get) and slot topology (filsys_slot_level) rather than a per-edition
 * hand-rolled count.  A device inode has no data blocks (addr[0] is a device
 * number), so it is skipped exactly as filsys_itrunc skips it. */

/* Count the blocks in the subtree rooted at the indirect block `blk`, which has
 * `levels` more levels of indirection below it (0 = single indirect: the block
 * holds data pointers; 1 = double; 2 = triple).  Counts the block itself. */
static int count_indirect(filsys_edition_t *fs, filsys_bno_t blk, int levels, uint64_t *out);

static int count_indirect_buf(filsys_edition_t *fs, filsys_bno_t blk, int levels, uint64_t *out, uint8_t *buf)
{
    if (blk == 0) {
        *out = 0;
        return 0;
    }
    if (fs->desc.ops->read_block(fs, blk, buf))
        return -EIO;   /* unreadable: the count cannot be trusted */
    uint64_t n = 1;    /* the indirect block itself */
    for (uint32_t i = 0; i < fs->desc.nindir; i++) {
        filsys_bno_t sub = ind_get(fs, buf, i);
        if (sub == 0)
            continue;
        if (levels == 0) {
            n++;
        } else {
            uint64_t subn;
            int rc = count_indirect(fs, sub, levels - 1, &subn);
            if (rc)
                return rc;
            n += subn;
        }
    }
    *out = n;
    return 0;
}

/* count_indirect proper: the block buffers on the heap, not the stack
 * (a kernel stack is small; see docs/native-drivers.md). */
static int count_indirect(filsys_edition_t *fs, filsys_bno_t blk, int levels, uint64_t *out)
{
    size_t bufsz = filsys_bufsize(fs);
    uint8_t *buf = filsys_alloc(FILSYS_AL_BLOCK, bufsz, 0);
    if (!buf) {
        filsys_free(FILSYS_AL_BLOCK, buf, bufsz);
        return -ENOMEM;
    }
    int r = count_indirect_buf(fs, blk, levels, out, buf);
    filsys_free(FILSYS_AL_BLOCK, buf, bufsz);
    return r;
}

int filsys_allocated_blocks(filsys_edition_t *fs, const filsys_inode_t *ip, uint64_t *out) {
    if (!is_data_inode(fs, ip)) {
        *out = 0;
        return 0;
    }
    uint64_t n = 0;
    for (int i = 0; i < fs->desc.niaddr; i++) {
        filsys_bno_t a = ip->addr[i];
        if (a == 0)
            continue;
        int level = filsys_slot_level(fs, ip->mode, i);
        if (level < 0) {
            n++;   /* direct block */
        } else {
            uint64_t sub;
            int rc = count_indirect(fs, a, level, &sub);
            if (rc)
                return rc;
            n += sub;
        }
    }
    *out = n;
    return 0;
}
