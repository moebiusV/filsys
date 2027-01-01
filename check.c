/* check.c - the shared integrity-check driver.
 *
 * icheck(8)+dcheck(8) in one pass, run through the per-edition ops in the
 * vtable (filsys_ops.h).  See the comment on filsys_check_common below.
 *
 * SPDX-License-Identifier: ISC
 */
#include "filsys_sys.h"
#include "filsys.h"
#include "filsys_ops.h"

/* ---- shared integrity-check driver --------------------------------------
 *
 * icheck(8)+dcheck(8) in one pass, run through the per-edition ops in the
 * vtable.  The block-accounting / dup-rescan / missing-block / link-count
 * logic is format-independent; the four things that differ (how an inode's
 * blocks are walked, how the allocator is walked, how a mode maps to a
 * checker state, and the salvage/repair actions) are vtable seams, so every
 * edition's *_check is a one-line call into this. */
static int is_regular(const filsys_edition_t *fs, const filsys_inode_t *ip);

/* Initialize an edition-level directory iterator.  check.c drives dir_iter
 * directly rather than the public filsys_dir_seek, which needs a filsys_t; the
 * state and its chunk buffer are one allocation, freed with filsys_free. */
static int check_iter_begin(filsys_edition_t *fs, const filsys_inode_t *ip,
                            filsys_iter_state_t **out) {
    size_t bufsz = filsys_bufsize(fs);
    filsys_iter_state_t *st = filsys_alloc(FILSYS_AL_SCRATCH, sizeof(*st) + bufsz, 0);
    if (!st)
        return -ENOMEM;
    st->bufsz = bufsz;
    st->fs = fs;
    st->ip = *ip;
    st->buf = (uint8_t *)(st + 1);
    st->buf_n = 0;
    st->buf_off = 0;
    st->next_off = 0;
    *out = st;
    return 0;
}
/* A growable vector for the directory pass: grown by alloc-copy-free, as the
 * engine's allocator has no realloc. */
typedef struct { uint8_t *v; size_t n, cap, w; } gvec_t;

static void *gvec_push(gvec_t *g) {
    if (g->n == g->cap) {
        size_t nc = g->cap ? g->cap * 2 : 64;
        uint8_t *nv = filsys_alloc(FILSYS_AL_SCRATCH, nc * g->w, 0);
        if (!nv)
            return NULL;
        if (g->v) {
            memcpy(nv, g->v, g->n * g->w);
            filsys_free(FILSYS_AL_SCRATCH, g->v, g->cap * g->w);
        }
        g->v = nv;
        g->cap = nc;
    }
    return g->v + g->n++ * g->w;
}

static void gvec_free(gvec_t *g) {
    if (g->v)
        filsys_free(FILSYS_AL_SCRATCH, g->v, g->cap * g->w);
    g->v = NULL;
    g->n = g->cap = 0;
}

/* An inode the first pass found fault with. */
typedef struct {
    uint32_t ino;
    uint8_t clear;   /* nothing in it can be trusted, else only what is past its end */
} suspect_t;

/* The first block number the address slot `i` of an FFS inode covers. */
static filsys_bno_t slot_first(const filsys_edition_t *fs, const filsys_inode_t *ip,
                               int i) {
    int level = filsys_slot_level(fs, ip->mode, i);
    if (level < 0)
        return (filsys_bno_t)i;
    filsys_bno_t first = (filsys_bno_t)fs->desc.ndaddr, span = fs->desc.nindir;
    while (level-- > 0) {
        first += span;
        span *= fs->desc.nindir;
    }
    return first;
}

/* Address slots of an FFS file or directory that lie wholly past its size
 * (fsck_ffs rejects such an inode).  With `drop` they are emptied.  Returns
 * how many. */
static int past_end(const filsys_edition_t *fs, filsys_inode_t *ip, int drop) {
    filsys_bno_t blocks = ip->size ? filsys_div(ip->size - 1, fs->desc.bsize) + 1 : 0;
    int n = 0;
    for (int i = 0; i < fs->desc.niaddr; i++) {
        if (!ip->addr[i] || slot_first(fs, ip, i) < blocks)
            continue;
        n++;
        if (drop)
            ip->addr[i] = 0;
    }
    return n;
}

static void suspect(gvec_t *s, uint32_t ino, int clear) {
    suspect_t *e = s ? gvec_push(s) : NULL;
    if (e) {
        e->ino = ino;
        e->clear = (uint8_t)clear;
    }
}

/* Clear or trim what the first pass found, as fsck_ffs does.  Returns how many
 * inodes were changed. */
static int mend_inodes(filsys_edition_t *fs, const gvec_t *s, int mode) {
    const struct filsys_ops *o = fs->desc.ops;
    int changed = 0;
    for (size_t k = 0; k < s->n; k++) {
        const suspect_t *e = (const suspect_t *)(s->v + k * s->w);
        filsys_inode_t ip;
        if (e->clear) {
            if (e->ino == fs->desc.rootino ||
                !filsys_query(mode, "clear inode %u", e->ino))
                continue;
            memset(&ip, 0, sizeof ip);
            ip.ino = e->ino;
        } else {
            if (o->inode->read_inode(fs, e->ino, &ip) || !ip.mode ||
                !past_end(fs, &ip, 1) ||
                !filsys_query(mode, "drop the blocks past the end of inode %u", e->ino))
                continue;
        }
        if (!o->inode->write_inode(fs, e->ino, &ip))
            changed++;
    }
    return changed;
}

/* icheck pass 1: mark every block an inode references in cx (bmap: used;
 * owner: the first inode to claim it), set state[] per inode, and count
 * used inodes and errors into rep. */
static void own_pass(filsys_edition_t *fs, uint32_t maxino, uint8_t *state,
                     filsys_chkctx_t *cxp, filsys_check_t *rep, gvec_t *bad) {
    const struct filsys_ops *o = fs->desc.ops;
    filsys_chkctx_t cx = *cxp;
    for (uint32_t ino = 1; ino <= maxino; ino++) {
        filsys_inode_t ip;
        if (o->inode->read_inode(fs, ino, &ip)) {
            if (!fs->quiet) printf("inode %u unreadable\n", ino);
            rep->errors++;
            continue;
        }
        uint8_t st = o->inode->inode_state(fs, ino, ip.mode);
        state[ino] = st;
        if (st == FILSYS_IN_UNALLOC)
            continue;   /* mode says free */
        rep->used_inodes++;
        if (st == FILSYS_IN_UNKNOWN) {
            if (!fs->quiet) printf("inode %u unknown type 0%o\n", ino, ip.mode & 0177777);
            rep->errors++;
            if (o->block_units)
                suspect(bad, ino, 1);
            continue;   /* unknown type: block addresses are untrusted */
        }
        if (st == FILSYS_IN_ICHR || st == FILSYS_IN_IBLK)
            continue;   /* device inode: addr[0] is a device number, not a block */
        /* Reported only: which is wrong, the size or the reader, is for a
         * person to say. */
        if (ip.size > o->max_file(&fs->desc)) {
            if (!fs->quiet) printf("inode %u size %llu is more than this format holds\n",
                                   ino, (unsigned long long)ip.size);
            rep->errors++;
        }
        cx.ino = ino;
        filsys_bno_t were = cx.bad_blocks;
        filsys_mark_blocks(fs, &ip, ino, &cx);
        if (!o->block_units)
            continue;
        if (cx.bad_blocks != were) {
            suspect(bad, ino, 1);
        } else if (past_end(fs, &ip, 0)) {
            if (!fs->quiet) printf("inode %u has blocks past its end\n", ino);
            rep->errors++;
            suspect(bad, ino, 0);
        }
    }
    *cxp = cx;
}

/* A name found naming a free inode, to be removed once the walk of the
 * directories is over. */
typedef struct {
    uint32_t dir, ino;
    char name[256];
} dangle_t;

/* Remove those names (BSD fsck's UNALLOCATED ... REMOVE).  An inode that
 * cannot be read keeps its name: it is not known to be free.  A name found
 * twice is removed only where looking it up gives the free inode. */
static void remove_dangling(filsys_edition_t *fs, const gvec_t *d,
                            uint32_t *ecount, int mode) {
    const struct filsys_ops *o = fs->desc.ops;
    for (size_t i = 0; i < d->n; i++) {
        const dangle_t *e = (const dangle_t *)(d->v + i * d->w);
        filsys_inode_t dir, ip;
        uint32_t found = 0;
        int none = e->ino > o->maxino(fs);
        ip.mode = 0;
        if ((!none && o->inode->read_inode(fs, e->ino, &ip)) ||
            o->inode->read_inode(fs, e->dir, &dir) ||
            o->dir->dir_lookup(fs, &dir, e->name, &found) || found != e->ino ||
            !filsys_query(mode, "remove the name \"%s\" in dir %u of %s inode %u",
                          e->name, e->dir, none ? "impossible" : "free", e->ino) ||
            o->dir->dir_remove(fs, &dir, e->name))
            continue;
        if (!none)
            ecount[e->ino]--;
        if (ip.mode) {          /* marked free, but not cleared */
            ip.mode = 0;
            ip.nlink = 0;
            (void)o->inode->write_inode(fs, e->ino, &ip);
        }
        if (!fs->quiet) printf("removed \"%s\" from dir %u\n", e->name, e->dir);
    }
}

/* FFS keeps "." and ".." on disk, and they must name the directory and the one
 * that names it; `edges` says which that is.  A directory with no one parent
 * is left to the other passes.  Repaired where `mode` allows. */
static void check_dots(filsys_edition_t *fs, uint32_t maxino, const uint8_t *state,
                       const gvec_t *edges, uint32_t *ecount, filsys_check_t *rep,
                       int mode) {
    const struct filsys_ops *o = fs->desc.ops;
    uint32_t *parent = filsys_alloc(FILSYS_AL_SCRATCH,
                                    ((size_t)maxino + 1) * sizeof(uint32_t), 1);
    if (!parent)
        return;
    for (size_t i = 0; i < edges->n; i++) {
        const uint32_t *e = (const uint32_t *)(edges->v + i * edges->w);
        parent[e[1]] = parent[e[1]] ? UINT32_MAX : e[0];
    }
    parent[fs->desc.rootino] = fs->desc.rootino;
    for (uint32_t ino = 1; ino <= maxino; ino++) {
        if (state[ino] != FILSYS_IN_IDIR)
            continue;
        for (int up = 0; up < 2; up++) {
            const char *name = up ? ".." : ".";
            uint32_t want = up ? parent[ino] : ino, have = 0;
            filsys_inode_t ip;
            if (!want || want == UINT32_MAX || o->inode->read_inode(fs, ino, &ip))
                continue;
            int there = !o->dir->dir_lookup(fs, &ip, name, &have);
            if (there && have == want)
                continue;
            if (!fs->quiet) printf("dir %u: \"%s\" names %u, not %u\n", ino, name, have, want);
            rep->errors++;
            if (!filsys_query(mode, "correct \"%s\" in dir %u", name, ino) ||
                (there && o->dir->dir_remove(fs, &ip, name)) ||
                o->dir->dir_add(fs, &ip, want, name) ||
                o->inode->write_inode(fs, ino, &ip))
                continue;
            if (there && have <= maxino && ecount[have])
                ecount[have]--;
            ecount[want]++;
        }
    }
    filsys_free(FILSYS_AL_SCRATCH, parent, ((size_t)maxino + 1) * sizeof(uint32_t));
}

/* One directory entry name, NUL-padded to the longest any edition stores
 * (2.11BSD's 63 characters), so that names compare with memcmp. */
enum { CK_NAMEW = 64 };

static int name_cmp(const uint8_t *a, const uint8_t *b) {
    return memcmp(a, b, CK_NAMEW);
}

static void name_swap(uint8_t *a, uint8_t *b) {
    for (int i = 0; i < CK_NAMEW; i++) {
        uint8_t t = a[i];
        a[i] = b[i];
        b[i] = t;
    }
}

static void name_sift(uint8_t *v, size_t at, size_t n) {
    for (size_t kid; (kid = 2 * at + 1) < n; at = kid) {
        if (kid + 1 < n && name_cmp(v + kid * CK_NAMEW, v + (kid + 1) * CK_NAMEW) < 0)
            kid++;
        if (name_cmp(v + at * CK_NAMEW, v + kid * CK_NAMEW) >= 0)
            return;
        name_swap(v + at * CK_NAMEW, v + kid * CK_NAMEW);
    }
}

/* A heapsort: a kernel has no qsort, and this needs no stack to speak of. */
static void name_sort(uint8_t *v, size_t n) {
    for (size_t at = n / 2; at-- > 0; )
        name_sift(v, at, n);
    while (n-- > 1) {
        name_swap(v, v + n * CK_NAMEW);
        name_sift(v, 0, n);
    }
}

/* What the driver keeps between its passes, too large for a kernel's stack. */
typedef struct {
    filsys_chkctx_t cx;
    filsys_check_t tmp;
    gvec_t bad, edges, names, dangling;
} check_work;

static int check_with(filsys_desc_t *fmt, filsys_edition_t *fs,
                      filsys_check_t *rep, int mode, check_work *w)
{
    if (fs->desc.nocheck) {   /* no allocator walk for this format yet */
        memset(rep, 0, sizeof *rep);
        if (!fs->quiet) printf("checking %s is not supported yet\n", fs->desc.name);
        return -1;
    }
    const struct filsys_ops *o = fmt->ops;
    memset(rep, 0, sizeof(*rep));

    /* Only the auto-fix modes (-p preen, -y yes, -i interactive) honour the
     * clean flag: they are the boot-time "skip a cleanly-unmounted filesystem"
     * fast path, matching System V's `fsck -p`.  A plain report fsck always
     * runs the full check, because s_fmod==0 only means "cleanly unmounted",
     * not "internally consistent" -- corruption (orphaned inodes, duplicate
     * blocks) can coexist with a clean flag, and System III's fsck always
     * full-checks regardless.  No "(use -f to force)" here: -f means force only
     * on fsck.filsys; on mount.filsys -f is "stay in foreground", so the hint
     * would lie.  The fsck manpage/README document -f. */
    if (o->is_clean(fs) &&
        (mode & (FILSYS_CK_PREEN | FILSYS_CK_YES | FILSYS_CK_ASK)) &&
        !(mode & (FILSYS_CK_SALVAGE | FILSYS_CK_FORCE))) {
        if (!(mode & FILSYS_CK_QUIET))
            if (!fs->quiet) printf("filesystem clean; skipped\n");
        return 0;
    }

    uint32_t maxino = o->maxino(fs);
    filsys_bno_t dstart = o->data_start(fs);
    filsys_bno_t dend   = o->data_end(fs);
    rep->inodes = maxino;

    /* 1. superblock sanity.  A bad superblock makes everything downstream
     * meaningless, so bail before the walks (nblk would underflow). */
    if (dstart >= dend || dend == 0) {
        if (!fs->quiet) printf("bad superblock: data start=%llu end=%llu\n", dstart, dend);
        rep->errors++;
        if (!fs->quiet) printf("superblock unusable; skipping check\n");
        return -1;
    }
    if (o->verify)
        o->verify(fs, rep, mode, filsys_query);
    filsys_bno_t nblk = dend - dstart;
    if (nblk >= SIZE_MAX / sizeof(uint32_t) - 1) {
        if (!fs->quiet) printf("too large to check on this machine\n");
        return -EFBIG;
    }

    filsys_chkctx_t *cx = &w->cx;
    cx->nblk = nblk;
    cx->bmap = filsys_alloc(FILSYS_AL_SCRATCH, (nblk + 7) / 8, 1);
    if (!cx->bmap)
        return -ENOMEM;
    /* owner table: name the inode that first claimed each block (BSD fsck's
     * phase-1b rescan), so a duplicate report says who already owns it. */
    const int owners = !(mode & FILSYS_CK_SILENT);
    if (owners)
        cx->owner = filsys_alloc(FILSYS_AL_SCRATCH, (nblk + 1) * sizeof(uint32_t), 1);
    if (owners && !cx->owner) {
        filsys_free(FILSYS_AL_SCRATCH, cx->bmap, (nblk + 7) / 8);
        return -ENOMEM;
    }

    uint8_t *state = filsys_alloc(FILSYS_AL_SCRATCH, maxino + 1, 1);
    if (!state) {
        if (cx->owner)
            filsys_free(FILSYS_AL_SCRATCH, cx->owner, (nblk + 1) * sizeof(uint32_t));
        filsys_free(FILSYS_AL_SCRATCH, cx->bmap, (nblk + 7) / 8);
        return -ENOMEM;
    }

    /* 2. icheck pass 1: mark every block referenced by an inode. */
    if (o->claim_meta)
        o->claim_meta(fs, cx);
    w->bad.w = sizeof(suspect_t);
    own_pass(fs, maxino, state, cx, rep, &w->bad);
    rep->errors += cx->errors;
    /* Clearing a file loses it, so preen leaves that to a person.  What was
     * found stays counted; the maps are read afresh. */
    if (!fs->readonly && (mode & (FILSYS_CK_YES | FILSYS_CK_ASK)) &&
        !(mode & FILSYS_CK_PREEN) && mend_inodes(fs, &w->bad, mode)) {
        filsys_check_t *again = &w->tmp;
        memset(again, 0, sizeof *again);
        memset(cx->bmap, 0, (nblk + 7) / 8);
        if (cx->owner)
            memset(cx->owner, 0, (nblk + 1) * sizeof(uint32_t));
        cx->errors = cx->bad_blocks = cx->dup_blocks = cx->used_blocks = 0;
        if (o->claim_meta)
            o->claim_meta(fs, cx);
        own_pass(fs, maxino, state, cx, again, NULL);
        rep->used_inodes = again->used_inodes;
    }
    gvec_free(&w->bad);

    /* Too many bad blocks leave the accounting untrustworthy (BSD fsck's
     * errflag), so skip the free-list and directory phases rather than report
     * phantom "missing" blocks. */
    if (cx->bad_blocks > FILSYS_MAXBADOK) {
        if (!fs->quiet) printf("too many bad blocks (%llu); skipping free-list and directory checks\n",
               cx->bad_blocks);
        filsys_free(FILSYS_AL_SCRATCH, state, maxino + 1);
        if (cx->owner)
            filsys_free(FILSYS_AL_SCRATCH, cx->owner, (nblk + 1) * sizeof(uint32_t));
        filsys_free(FILSYS_AL_SCRATCH, cx->bmap, (nblk + 7) / 8);
        return -1;
    }

    if (mode & FILSYS_CK_SALVAGE) {
        filsys_bno_t nf = o->makefree(fs, cx);
        if (!fs->quiet) printf("salvaged: free space rebuilt (%llu free blocks)\n", nf);
        filsys_free(FILSYS_AL_SCRATCH, state, maxino + 1);
        if (cx->owner)
            filsys_free(FILSYS_AL_SCRATCH, cx->owner, (nblk + 1) * sizeof(uint32_t));
        filsys_free(FILSYS_AL_SCRATCH, cx->bmap, (nblk + 7) / 8);
        return rep->errors ? -1 : 0;
    }

    /* A format with free maps (claim_meta) has them rebuilt by a repairing
     * run; the rebuild needs the used map as it is before the free walk. */
    int repair = o->claim_meta && !fs->readonly &&
                 (mode & (FILSYS_CK_PREEN | FILSYS_CK_YES | FILSYS_CK_ASK));
    size_t mapsize = (size_t)((nblk + 7) / 8);
    uint8_t *used = repair ? filsys_alloc(FILSYS_AL_SCRATCH, mapsize, 0) : NULL;
    if (used)
        memcpy(used, cx->bmap, mapsize);
    uint32_t before = rep->errors, filerrs = cx->errors;
    int rebuilt = 0;

    /* 3. walk the allocator exactly as it would hand blocks out, marking free
     * blocks into cx->bmap (a free block already used is a duplicate). */
    o->walk_free(fs, cx, rep);

    /* 4. missing blocks: in the data area but neither used nor free. */
    for (uint32_t off = 0; off < nblk; off++)
        if (!(cx->bmap[off >> 3] & (uint8_t)(1u << (off & 7)))) {
            rep->missing_blocks++;
            rep->errors++;
        }

    rep->used_blocks = cx->used_blocks;
    rep->dup_blocks  = cx->dup_blocks;

    /* Rebuilt before preen, which allocates from these maps.  Not when the
     * files themselves are in doubt: what they hold is then not known. */
    if (used) {
        if (rep->errors > before && !filerrs &&
            filsys_query(mode, "rebuild the free maps and summaries")) {
            memcpy(cx->bmap, used, mapsize);
            o->makefree(fs, cx);
            rebuilt = 1;
        }
        filsys_free(FILSYS_AL_SCRATCH, used, mapsize);
    }

    /* What the superblock holds on disk, where an edition keeps totals, is
     * evidence for or against reading it that way (filsys_faults).  As read,
     * not the loader's recount.  Against: a total bigger than the volume, which
     * no system wrote; no totals at all, or no time, which none leaves. */
    if (fmt->alloc == &freelist_alloc_ops && fs->fl.has_totals) {
        uint64_t nfree = rep->inodes - rep->used_inodes;
        /* a count of nothing would match any blank word */
        rep->agree = (fs->fl.disk_tfree && fs->fl.disk_tfree == rep->free_blocks) +
                     (fs->fl.disk_tinode && fs->fl.disk_tinode == nfree);
        rep->doubt = 4 * ((fs->fl.disk_tfree > fs->fsize) +
                          (fs->fl.disk_tinode > rep->inodes)) +
                     (!fs->fl.disk_tfree && !fs->fl.disk_tinode && rep->free_blocks) +
                     !fs->fl.disk_time + fs->fl.broken_name;
    }

    /* 4b. superblock free-space totals (System III/V fsck's "FREE BLK COUNT
     * WRONG IN SUPERBLK" / "FREE INODE COUNT WRONG IN SUPERBLK").  Only the
     * free-list editions whose superblock actually carries s_tfree/s_tinode:
     * the pack4/magic-free s5fs forms recompute them (their on-disk words are
     * unmaintained), V6 has 16-bit words, V1/PDP-7 and the V8-family use other
     * allocators.  Compare the walked counts against the on-disk totals. */
    if (fmt->alloc == &freelist_alloc_ops && !fmt->sb_decode &&
        !fmt->isize_count && (!fmt->pack4 || fmt->magic)) {
        /* cached counts, which a crash leaves stale: no survey rules a reading
         * out by them */
        const int counted = !(mode & FILSYS_CK_SILENT);
        if (rep->free_blocks != fs->fl.tfree) {
            if (!fs->quiet) printf("free block count wrong in superblock: %llu free but s_tfree=%llu\n",
                   rep->free_blocks, fs->fl.tfree);
            rep->errors += counted;
        }
        if (rep->inodes - rep->used_inodes != fs->fl.tinode) {
            if (!fs->quiet) printf("free inode count wrong in superblock: %u free but s_tinode=%u\n",
                   rep->inodes - rep->used_inodes, fs->fl.tinode);
            rep->errors += counted;
        }
        /* Repaired as System V fsck does ("FREE BLK COUNT WRONG IN SUPERBLK
         * (SALVAGED)"): the walked counts are the truth.  Only when the free
         * list itself is whole (nothing missing, nothing twice); otherwise -s
         * rebuilds the list and the totals with it. */
        if ((mode & (FILSYS_CK_PREEN | FILSYS_CK_YES)) && !fs->readonly &&
            !rep->missing_blocks && !rep->dup_blocks &&
            (rep->free_blocks != fs->fl.tfree ||
             rep->inodes - rep->used_inodes != fs->fl.tinode)) {
            fs->fl.tfree = rep->free_blocks;
            fs->fl.tinode = rep->inodes - rep->used_inodes;
            if (fs->desc.ops->mark_dirty && fs->desc.ops->mark_dirty(fs) == 0)
                if (!fs->quiet) printf("superblock totals corrected\n");
        }
    }

    /* 5. dcheck: directory link counts. */
    size_t ecsize = ((size_t)maxino + 1) * sizeof(uint32_t);
    uint32_t *ecount = filsys_alloc(FILSYS_AL_SCRATCH, ecsize, 1);
    /* edges: (directory, subdirectory) pairs, not counting "." and "..", for
     * the reachability check below; names: one directory's names at a time. */
    w->edges.w = 2 * sizeof(uint32_t);
    w->names.w = CK_NAMEW;
    w->dangling.w = sizeof(dangle_t);
    if (ecount) {
        for (uint32_t ino = 1; ino <= maxino; ino++) {
            filsys_inode_t ip;
            if (o->inode->read_inode(fs, ino, &ip))
                continue;
            if (state[ino] != FILSYS_IN_IDIR)
                continue;
            filsys_iter_state_t *it = NULL;
            w->names.n = 0;
            uint64_t where = 0;
            if (o->dir->dir_salvage &&
                o->dir->dir_salvage(fs, &ip, 0, &where) == 1) {
                if (!fs->quiet) printf("dir %u: corrupt at byte %llu\n", ino,
                       (unsigned long long)where);
                rep->errors++;
                if (!fs->readonly && !(mode & FILSYS_CK_PREEN) &&
                    filsys_query(mode, "salvage dir %u", ino))
                    (void)o->dir->dir_salvage(fs, &ip, 1, &where);
            }
            if (check_iter_begin(fs, &ip, &it) == 0) {
                uint32_t dno; const char *name; uint16_t namlen; uint64_t next;
                int rc;
                while ((rc = o->dir->dir_iter(it, &dno, &name, &namlen, &next)) == 1) {
                    int dot = name[0] == '.' &&
                              (namlen == 1 || (namlen == 2 && name[1] == '.'));
                    if (fmt->synth_dot && dot)
                        continue;   /* synthesized "." / ".." */
                    if (dno == 0)
                        continue;
                    uint8_t *nm = gvec_push(&w->names);
                    if (nm) {
                        memset(nm, 0, CK_NAMEW);
                        memcpy(nm, name, namlen < CK_NAMEW ? namlen : CK_NAMEW - 1);
                    }
                    if (!dot && dno <= maxino && state[dno] == FILSYS_IN_IDIR) {
                        uint32_t *e = gvec_push(&w->edges);
                        if (e) {
                            e[0] = ino;
                            e[1] = dno;
                        }
                    }
                    if (dno > maxino) {
                        if (!fs->quiet) printf("%u bad; %u/%.*s\n", dno, ino, (int)namlen, name);
                        rep->errors++;
                        dangle_t *e = !dot && namlen < sizeof e->name
                                          ? gvec_push(&w->dangling) : NULL;
                        if (e) {
                            memset(e, 0, sizeof *e);
                            e->dir = ino;
                            e->ino = dno;
                            memcpy(e->name, name, namlen);
                        }
                        continue;
                    }
                    if (!filsys_in_allocated(state[dno])) {
                        if (!fs->quiet) printf("dir %u references free inode %u\n", ino, dno);
                        rep->errors++;
                        dangle_t *e = !dot && state[dno] == FILSYS_IN_UNALLOC &&
                                      namlen < sizeof e->name
                                          ? gvec_push(&w->dangling) : NULL;
                        if (e) {
                            memset(e, 0, sizeof *e);
                            e->dir = ino;
                            e->ino = dno;
                            memcpy(e->name, name, namlen);
                        }
                    }
                    if (ecount[dno] < INT32_MAX)
                        ecount[dno]++;
                }
                if (rc < 0) {
                    /* A hole or an unreadable block: the rest of the
                     * directory is not walked, and its entries are not
                     * counted. */
                    if (!fs->quiet) printf("dir %u: unreadable past byte %llu (%s)\n", ino,
                           (unsigned long long)it->next_off, filsys_host_strerror(-rc));
                    rep->errors++;
                }
                filsys_free(FILSYS_AL_SCRATCH, it, sizeof(filsys_iter_state_t) + it->bufsz);
                /* The same name twice in one directory (System V fsck's
                 * "DUPLICATE ENTRY"): lookup finds only the first. */
                if (w->names.n > 1) {
                    name_sort(w->names.v, w->names.n);
                    for (size_t i = 1; i < w->names.n; i++)
                        if (!name_cmp(w->names.v + (i - 1) * CK_NAMEW, w->names.v + i * CK_NAMEW)) {
                            if (!fs->quiet) printf("dir %u: name \"%s\" appears more than once\n", ino,
                                   (const char *)(w->names.v + i * CK_NAMEW));
                            rep->errors++;
                        }
                }
            }
        }
        if ((mode & (FILSYS_CK_PREEN | FILSYS_CK_YES | FILSYS_CK_ASK)) &&
            !fs->readonly && !cx->errors)
            remove_dangling(fs, &w->dangling, ecount, mode);
        if (o->block_units)
            check_dots(fs, maxino, state, &w->edges, ecount, rep,
                       !fs->readonly && !cx->errors &&
                           !(mode & FILSYS_CK_PREEN) ? mode : 0);
        /* Reachability (System V fsck's pass 3, "UNREF DIR"): every directory
         * must be found from the root through names other than "." and "..".
         * A directory renamed into its own subtree, for one, keeps all its link
         * counts right and is still lost, with everything under it. */
        if (state[fmt->rootino] == FILSYS_IN_IDIR) {
            uint8_t *reach = filsys_alloc(FILSYS_AL_SCRATCH, maxino + 1, 1);
            if (reach) {
                reach[fmt->rootino] = 1;
                for (int grew = 1; grew; ) {
                    grew = 0;
                    for (size_t i = 0; i < w->edges.n; i++) {
                        const uint32_t *e = (const uint32_t *)(w->edges.v + i * w->edges.w);
                        if (reach[e[0]] && !reach[e[1]]) {
                            reach[e[1]] = 1;
                            grew = 1;
                        }
                    }
                }
                for (uint32_t ino = 1; ino <= maxino; ino++)
                    if (state[ino] == FILSYS_IN_IDIR && !reach[ino]) {
                        if (!fs->quiet) printf("dir %u is not reachable from the root\n", ino);
                        rep->errors++;
                    }
                filsys_free(FILSYS_AL_SCRATCH, reach, maxino + 1);
            }
        }
        for (uint32_t ino = 1; ino <= maxino; ino++) {
            filsys_inode_t ip;
            if (o->inode->read_inode(fs, ino, &ip))
                continue;
            int cnt = (int)ecount[ino];
            if (fmt->hiddenino && ino == fmt->hiddenino)
                continue;   /* a journal file: no name, one link, by design */
            /* Any allocated inode that is not a directory must carry a directory
             * entry; one with zero entries is an orphan (System III fsck's "UNREF
             * FILE").  Tested by exclusion -- !fs_is_dir -- so it holds for every
             * file type a future edition might add (regular, symlink, FIFO,
             * socket, char/block/multiplexed device), not just the ones is_regular
             * names today.  It fires whatever nlink claims: hard_remove leaves
             * unlink-while-open files here (allocated, nlink == 0) until the last
             * close, and the nlink equality below would pass (0 == 0) and hide it.
             * Directories are excluded: their link count is a subdir count, not an
             * entry count, and their orphan state is the preen reconnect path.
             * The allocated guard matters: a mode-0 (free) inode is not an orphan. */
            if (filsys_in_allocated(state[ino]) && !fs_is_dir(fs, &ip) &&
                cnt == 0 && ino != fmt->rootino && ino != fmt->badino &&
                (!fmt->hiddenino || ino != fmt->hiddenino)) {
                if (!fs->quiet) printf("%u entries=0 link=%d (unreferenced)\n", ino, ip.nlink);
                rep->orphaned++;
                rep->errors++;
                continue;
            }
            if (cnt == ip.nlink)
                continue;
            if (state[ino] == FILSYS_IN_UNALLOC && cnt == 0)
                continue;
            if (fmt->synth_dot &&
                (state[ino] == FILSYS_IN_IDIR || state[ino] == FILSYS_IN_ICHR ||
                 state[ino] == FILSYS_IN_IBLK))
                continue;   /* directory/device link counts are synthesized */
            if (fmt->synth_dot && ino == fmt->rootino)
                continue;   /* root's own link is a synthesized mount point */
            if (!fs->quiet) printf("%u entries=%d link=%d%s\n", ino, cnt, ip.nlink,
                   cnt > ip.nlink && !fs_is_dir(fs, &ip) ? " (too low: unsafe)" : "");
            if (cnt > ip.nlink && !fs_is_dir(fs, &ip))
                rep->short_links++;
            rep->errors++;
        }
        if (mode & (FILSYS_CK_PREEN | FILSYS_CK_YES | FILSYS_CK_ASK))
            filsys_preen(fs, ecount, state, maxino, mode);
        filsys_free(FILSYS_AL_SCRATCH, ecount, ecsize);
    }
    gvec_free(&w->edges);
    gvec_free(&w->names);
    gvec_free(&w->dangling);

    /* Preen clears inodes and leaves their blocks marked: rebuild again. */
    if (repair && !filerrs && rep->errors &&
        (rebuilt || (mode & (FILSYS_CK_PREEN | FILSYS_CK_YES)))) {
        filsys_check_t *scratch = &w->tmp;
        memset(scratch, 0, sizeof *scratch);
        memset(cx->bmap, 0, mapsize);
        cx->errors = 0;
        o->claim_meta(fs, cx);
        own_pass(fs, maxino, state, cx, scratch, NULL);
        if (!cx->errors)
            o->makefree(fs, cx);
    }

    filsys_free(FILSYS_AL_SCRATCH, state, maxino + 1);
    if (cx->owner)
        filsys_free(FILSYS_AL_SCRATCH, cx->owner, (nblk + 1) * sizeof(uint32_t));
    filsys_free(FILSYS_AL_SCRATCH, cx->bmap, (nblk + 7) / 8);

    if (!(mode & FILSYS_CK_QUIET))
        if (!fs->quiet) printf("used blocks=%llu  free blocks=%llu  missing=%llu  dup=%llu  inodes=%u/%u used  errors=%u\n",
               rep->used_blocks, rep->free_blocks, rep->missing_blocks,
               rep->dup_blocks, rep->used_inodes, rep->inodes, rep->errors);
    if (rep->missing_blocks > 0 && !(mode & FILSYS_CK_QUIET))
        if (!fs->quiet) printf("missing=%llu: blocks in neither a file nor the free list.  A crash or a\n"
               "failed write leaves them (a leak, not damage), and so does a disk restored\n"
               "by restor(8), which writes no free list.  `-s` (icheck -s) rebuilds the\n"
               "free list from the block map.\n",
               rep->missing_blocks);
    return rep->errors ? -1 : 0;
}

int filsys_check_common(filsys_desc_t *fmt, filsys_edition_t *fs,
                        filsys_check_t *rep, int mode)
{
    check_work *w = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *w, 1);
    if (!w)
        return -ENOMEM;
    int rc = check_with(fmt, fs, rep, mode, w);
    filsys_free(FILSYS_AL_SCRATCH, w, sizeof *w);
    return rc;
}

/* ---- shared maintenance: ncheck / clri / preen / resolve-dups ------------ */

/* True if the inode is a regular file (not a directory or device).  V1/PDP-7
 * detect directories and devices through their callbacks; the V6/V7 family
 * derives both from the type bits (V6's regular file is type 0, so ifreg==0). */
static int is_regular(const filsys_edition_t *fs, const filsys_inode_t *ip) {
    if (fs->desc.is_dir)
        return !fs->desc.is_dir(fs, ip) && !fs->desc.is_device(fs, ip);
    uint32_t t = ip->mode & fs->desc.ifmt;
    return t == fs->desc.ifreg || (fs->desc.iflnk && t == fs->desc.iflnk);   /* symlinks carry data too */
}

/* True if the inode is a device (char/block/multiplexed), whose addr[0] is a
 * device number rather than a block. */
static int is_device(const filsys_edition_t *fs, const filsys_inode_t *ip) {
    if (fs->desc.is_device)
        return fs->desc.is_device(fs, ip);
    uint32_t t = ip->mode & fs->desc.ifmt;
    return t == fs->desc.ifchr || t == fs->desc.ifblk ||
           (fs->desc.ifmpc && t == fs->desc.ifmpc) || (fs->desc.ifmpb && t == fs->desc.ifmpb);
}

/* The on-disk mode for a freshly created recovery directory. */
static uint32_t dir_mode(const filsys_edition_t *fs) {
    if (fs->desc.to_disk_mode)
        return fs->desc.to_disk_mode(fs, 0777, FILSYS_FT_DIR);
    return 0777 | fs->desc.ifdir;
}

static void ncheck_dir(filsys_edition_t *fs, uint32_t dirino, const char *prefix,
                       uint32_t target, int *found, int depth);

/* Recursively walk the directory tree from `dirino`, printing the pathname(s)
 * of `target` and descending into subdirectories. */
static void ncheck_dir_with(filsys_edition_t *fs, uint32_t dirino, const char *prefix,
                       uint32_t target, int *found, int depth, char *path,
                       filsys_inode_t *ip, filsys_inode_t *cip) {
    if (depth > 64)
        return;                       /* guard against a directory cycle */
    if (fs->desc.ops->inode->read_inode(fs, dirino, ip))
        return;
    if (!fs_is_dir(fs, ip))
        return;
    filsys_iter_state_t *it = NULL;
    if (check_iter_begin(fs, ip, &it))
        return;
    uint32_t eino; const char *name; uint16_t namlen; uint64_t next;
    int rc;
    while ((rc = fs->desc.ops->dir->dir_iter(it, &eino, &name, &namlen, &next)) == 1) {
        if (eino == 0)
            continue;
        if (name[0] == '.' &&
            (namlen == 1 || (namlen == 2 && name[1] == '.')))
            continue;                 /* skip "." and ".." */
        if (prefix[1] == 0)           /* prefix is "/" */
            snprintf(path, (1024), "/%.*s", (int)namlen, name);
        else
            snprintf(path, (1024), "%s/%.*s", prefix, (int)namlen, name);
        if (eino == target) {
            if (!fs->quiet) printf("%u\t%s\n", target, path);
            *found = 1;
        }
        if (fs->desc.ops->inode->read_inode(fs, eino, cip) == 0 && fs_is_dir(fs, cip))
            ncheck_dir(fs, eino, path, target, found, depth + 1);
    }
    filsys_free(FILSYS_AL_SCRATCH, it, sizeof(filsys_iter_state_t) + it->bufsz);
}

static void ncheck_dir(filsys_edition_t *fs, uint32_t dirino, const char *prefix,
                       uint32_t target, int *found, int depth) {
    struct { char path[1024]; filsys_inode_t ip, cip; } *b =
        filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return;
    ncheck_dir_with(fs, dirino, prefix, target, found, depth, b->path, &b->ip,
                    &b->cip);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
}

int filsys_ncheck(filsys_edition_t *fs, uint32_t ino)
{
    int found = 0;
    ncheck_dir(fs, fs->desc.rootino, "/", ino, &found, 0);
    if (!found)
        if (!fs->quiet) printf("%u: not found\n", ino);
    return 0;
}

int filsys_clri(filsys_edition_t *fs, uint32_t ino)
{
    uint32_t maxino = fs->desc.ops->maxino(fs);
    if (ino == 0 || ino > maxino)
        return -EINVAL;
    filsys_inode_t ip;
    memset(&ip, 0, sizeof(ip));
    ip.ino = ino;
    int rc = fs->desc.ops->inode->write_inode(fs, ino, &ip);
    if (rc == 0)
        if (!fs->quiet) printf("cleared inode %u\n", ino);
    return rc;
}

/* Count directory entries that name `target` -- a directory's link count is the
 * number of entries pointing at it: its own "." and ".." plus each child
 * directory's "..".  Preen's reconnects repoint orphan ".." entries, which the
 * stale ecount from the dcheck pass can no longer predict, so root's and
 * lost+found's counts are recomputed from the final structure this way. */
static uint32_t count_links_to(filsys_edition_t *fs, uint32_t target, uint32_t maxino)
{
    uint32_t cnt = 0;
    for (uint32_t ino = 1; ino <= maxino; ino++) {
        filsys_inode_t ip;
        if (fs->desc.ops->inode->read_inode(fs, ino, &ip) != 0)
            continue;
        if (!fs_is_dir(fs, &ip))
            continue;
        filsys_iter_state_t *it = NULL;
        if (check_iter_begin(fs, &ip, &it) != 0)
            continue;
        uint32_t eino; const char *name; uint16_t namlen; uint64_t next;
        int rc;
        while ((rc = fs->desc.ops->dir->dir_iter(it, &eino, &name, &namlen, &next)) == 1) {
            if (fs->desc.synth_dot && name[0] == '.' &&
                (namlen == 1 || (namlen == 2 && name[1] == '.')))
                continue;   /* synthesized "." / ".." (PDP-7) */
            if (eino == target)
                cnt++;
        }
        filsys_free(FILSYS_AL_SCRATCH, it, sizeof(filsys_iter_state_t) + it->bufsz);
    }
    return cnt;
}

/* Preen: fix the safe subset without prompting.  Ensures lost+found exists
 * (named "lostfils" where 8-char names can't hold "lost+found"), clears
 * free-but-referenced inodes, reconnects orphaned regular files, and corrects
 * link counts. */
static void preen_with(filsys_edition_t *fs, const uint32_t *ecount,
                       const uint8_t *state, uint32_t maxino, int mode,
                       filsys_inode_t *ino3)
{
    filsys_inode_t *root = &ino3[0], *lf = &ino3[1], *ip = &ino3[2];
    const char *lfname = fs->desc.max_namlen < 10 ? "lostfils" : "lost+found";
    uint32_t lf_ino = 0;
    if (fs->desc.ops->inode->read_inode(fs, fs->desc.rootino, root) == 0 &&
        fs->desc.ops->dir->dir_lookup(fs, root, lfname, &lf_ino) != 0) {
        if (fs->desc.ops->ialloc(fs, &lf_ino) == 0) {
            memset(lf, 0, sizeof(*lf));
            lf->ino = lf_ino;
            lf->mode = dir_mode(fs);
            lf->nlink = 2;
            fs->desc.ops->inode->write_inode(fs, lf_ino, lf);
            if (!fs->desc.synth_dot) {     /* PDP-7 synthesizes "." / ".." */
                fs->desc.ops->dir->dir_add(fs, lf, lf_ino, ".");
                fs->desc.ops->dir->dir_add(fs, lf, fs->desc.rootino, "..");
            }
            fs->desc.ops->dir->dir_add(fs, root, lf_ino, lfname);
            root->nlink++;
            fs->desc.ops->inode->write_inode(fs, fs->desc.rootino, root);
            if (!fs->quiet) printf("created lost+found (inode %u)\n", lf_ino);
        }
    }

    for (uint32_t ino = 1; ino <= maxino; ino++) {
        int cnt = (int)ecount[ino];
        if (fs->desc.ops->inode->read_inode(fs, ino, ip) != 0)
            continue;
        if (!filsys_in_allocated(state[ino])) {
            if (cnt != 0 && filsys_query(mode, "clear free-but-referenced inode %u", ino)) {
                ip->mode = 0;
                ip->nlink = 0;
                fs->desc.ops->inode->write_inode(fs, ino, ip);
                if (!fs->quiet) printf("cleared free-but-referenced inode %u\n", ino);
            }
            continue;
        }
        /* An allocated inode with no directory entry is an orphan (hard_remove's
         * unlink-while-open leaves nlink == 0 here); don't let the nlink-equality
         * shortcut (0 == 0) skip it before the reconnect below. */
        if (cnt == ip->nlink && cnt != 0)
            continue;
        if (ino == fs->desc.rootino || ino == lf_ino || ino == fs->desc.badino ||
            (fs->desc.hiddenino && ino == fs->desc.hiddenino))
            continue;   /* root/lost+found: nlink just set, ecount stale; the
                         * bad-block inode is nameless by design (nlink 0, no entry) */
        if (cnt == 0) {
            if (lf_ino == 0)
                continue;
            if (!is_regular(fs, ip)) {
                /* A non-data orphan (FIFO, socket, device, unknown type) has
                 * nothing to preserve: clear the inode, as System III fsck does
                 * for a zero-length UNREF inode.  A directory never lands here
                 * (its own "." entry is always counted). */
                if (filsys_query(mode, "clear unreferenced inode %u", ino)) {
                    ip->mode = 0;
                    ip->nlink = 0;
                    fs->desc.ops->inode->write_inode(fs, ino, ip);
                    if (!fs->quiet) printf("cleared unreferenced inode %u\n", ino);
                }
                continue;
            }
            char name[16];
            snprintf(name, sizeof(name), "%u", ino);
            if (filsys_query(mode, "reconnect inode %u to lost+found", ino) &&
                fs->desc.ops->inode->read_inode(fs, lf_ino, lf) == 0 &&
                fs->desc.ops->dir->dir_add(fs, lf, ino, name) == 0) {
                ip->nlink = 1;
                fs->desc.ops->inode->write_inode(fs, ino, ip);
                fs->desc.ops->inode->write_inode(fs, lf_ino, lf);
                if (!fs->quiet) printf("reconnected inode %u to lost+found\n", ino);
            }
        } else if (cnt == 1 && state[ino] == FILSYS_IN_IDIR && !fs->desc.synth_dot &&
                   lf_ino != 0) {
            /* An orphaned directory: its only entry is its own "." (cnt == 1),
             * and its ".." still points at a parent that no longer lists it.
             * Reconnect it to lost+found and repoint ".." so the old parent's
             * entry count drops back -- a dangling ".." would otherwise leave
             * the parent (often root) one link low, which nothing else repairs. */
            char name[16];
            uint32_t up;
            snprintf(name, sizeof(name), "%u", ino);
            /* a crash inside rmdir leaves a directory with no ".." at all */
            if (filsys_query(mode, "reconnect dir inode %u to lost+found", ino) &&
                fs->desc.ops->inode->read_inode(fs, lf_ino, lf) == 0 &&
                (fs->desc.ops->dir->dir_lookup(fs, ip, "..", &up) != 0 ||
                 fs->desc.ops->dir->dir_remove(fs, ip, "..") == 0) &&
                fs->desc.ops->dir->dir_add(fs, ip, lf_ino, "..") == 0 &&
                fs->desc.ops->dir->dir_add(fs, lf, ino, name) == 0) {
                ip->nlink = 2;
                fs->desc.ops->inode->write_inode(fs, ino, ip);
                lf->nlink++;
                fs->desc.ops->inode->write_inode(fs, lf_ino, lf);
                if (!fs->quiet) printf("reconnected dir inode %u to lost+found\n", ino);
            }
        } else {
            if (fs->desc.synth_dot && !is_regular(fs, ip))
                continue;   /* PDP-7: dir/device nlink is synthesized */
            int old = ip->nlink;
            if (filsys_query(mode, "fix link count of inode %u from %d to %d",
                             ino, old, cnt)) {
                ip->nlink = (int32_t)cnt;
                fs->desc.ops->inode->write_inode(fs, ino, ip);
                if (!fs->quiet) printf("inode %u link count %d -> %d\n", ino, old, ip->nlink);
            }
        }
    }

    /* Root and lost+found were skipped above because their link counts depend on
     * the ".." entries reconnects just repointed; recompute them from the final
     * directory structure (the dcheck's ecount is stale by now). */
    if (!fs->desc.synth_dot) {
        uint32_t targets[2] = { fs->desc.rootino, lf_ino };
        for (size_t t = 0; t < 2; t++) {
            if (targets[t] == 0)
                continue;
            if (fs->desc.ops->inode->read_inode(fs, targets[t], ip) != 0)
                continue;
            uint32_t want = count_links_to(fs, targets[t], maxino);
            if (want != (uint32_t)ip->nlink) {
                if (!fs->quiet) printf("inode %u link count %d -> %u\n", targets[t], ip->nlink, want);
                ip->nlink = (int32_t)want;
                fs->desc.ops->inode->write_inode(fs, targets[t], ip);
            }
        }
    }
}

void filsys_preen(filsys_edition_t *fs, const uint32_t *ecount, const uint8_t *state,
                  uint32_t maxino, int mode)
{
    filsys_inode_t *ino3 = filsys_alloc(FILSYS_AL_SCRATCH, 3 * sizeof *ino3, 1);
    if (!ino3)
        return;
    preen_with(fs, ecount, state, maxino, mode, ino3);
    filsys_free(FILSYS_AL_SCRATCH, ino3, 3 * sizeof *ino3);
}

/* Resolve duplicate blocks (salv -a): copy each block referenced twice to a
 * fresh block and re-point the second reference, then rebuild the free list. */
int filsys_resolve_dups(filsys_edition_t *fs)
{
    uint32_t maxino = fs->desc.ops->maxino(fs);
    filsys_bno_t dstart = fs->desc.ops->data_start(fs);
    filsys_bno_t dend   = fs->desc.ops->data_end(fs);
    filsys_bno_t nblk   = dend - dstart;

    filsys_chkctx_t cx;
    memset(&cx, 0, sizeof(cx));
    cx.nblk = nblk;
    cx.bmap = filsys_alloc(FILSYS_AL_SCRATCH, (nblk + 7) / 8, 1);
    if (!cx.bmap)
        return -ENOMEM;

    /* `units` of them: the fragments, where a format's blocks have parts */
    struct dup { filsys_bno_t blk; uint32_t ino, units; int idx; };
    struct dup *dups = NULL;
    size_t ndup = 0, cap = 0;

    /* what the format itself holds is nobody else's */
    if (fs->desc.ops->claim_meta)
        fs->desc.ops->claim_meta(fs, &cx);
    uint32_t full = fs->desc.ops->block_units
                        ? fs->desc.ops->block_units(fs, NULL, 0) : 1;

    for (uint32_t ino = 1; ino <= maxino; ino++) {
        filsys_inode_t ip;
        if (fs->desc.ops->inode->read_inode(fs, ino, &ip))
            continue;
        if (ip.mode == 0)
            continue;
        if (is_device(fs, &ip))
            continue;   /* device inode: addr[0] is a device number */
        cx.ino = ino;
        for (int i = 0; i < fs->desc.niaddr; i++) {
            filsys_bno_t a = ip.addr[i];
            if (a == 0)
                continue;
            int level = filsys_slot_level(fs, ip.mode, i);
            if (level >= 0) {
                filsys_mark_tree(fs, &cx, a, level);
                continue;
            }
            uint32_t units = fs->desc.ops->block_units
                ? fs->desc.ops->block_units(fs, &ip, (filsys_bno_t)i) : 1;
            if (a < dstart || a >= dend || units > dend - a) {
                if (!fs->quiet) printf("block %llu bad; inode=%u\n", a, ino);
                continue;
            }
            filsys_bno_t off = a - dstart;
            int taken = 0;
            for (uint32_t u = 0; u < units; u++)
                taken |= cx.bmap[(off + u) >> 3] >> ((off + u) & 7) & 1;
            if (taken) {
                if (ndup == cap) {
                    size_t ncap = cap ? cap * 2 : 16;
                    struct dup *nb = filsys_alloc(FILSYS_AL_SCRATCH, ncap * sizeof(*nb), 0);
                    if (!nb) {
                        if (!fs->quiet) printf("out of memory tracking duplicates\n");
                        filsys_free(FILSYS_AL_SCRATCH, dups, cap * sizeof(*dups));
                        filsys_free(FILSYS_AL_SCRATCH, cx.bmap, (nblk + 7) / 8);
                        return -ENOMEM;
                    }
                    if (dups)
                        memcpy(nb, dups, ndup * sizeof(*nb));
                    filsys_free(FILSYS_AL_SCRATCH, dups, cap * sizeof(*dups));
                    dups = nb;
                    cap = ncap;
                }
                dups[ndup].blk = a;
                dups[ndup].ino = ino;
                dups[ndup].idx = i;
                dups[ndup].units = units;
                ndup++;
            } else {
                for (uint32_t u = 0; u < units; u++)
                    cx.bmap[(off + u) >> 3] |= (uint8_t)(1u << ((off + u) & 7));
                cx.used_blocks += units;
            }
        }
        if (fs->desc.ops->inode->mark_extra)
            (void)fs->desc.ops->inode->mark_extra(fs, &ip, &cx);
    }
    /* those met while walking indirect blocks, which are left as they are */
    filsys_bno_t deeper = cx.dup_blocks;
    if (deeper)
        if (!fs->quiet) printf("%llu duplicate(s) under indirect blocks: not resolved\n", deeper);

    if (ndup == 0) {
        if (!deeper)
            if (!fs->quiet) printf("no duplicate blocks\n");
        filsys_free(FILSYS_AL_SCRATCH, cx.bmap, (nblk + 7) / 8);
        return deeper ? -1 : 0;
    }

    if (!fs->quiet) printf("%zu duplicate block(s); rebuilding free list\n", ndup);
    fs->desc.ops->makefree(fs, &cx);

    int resolved = 0;
    for (size_t k = 0; k < ndup; k++) {
        filsys_bno_t blk = dups[k].blk;
        uint32_t ino = dups[k].ino;
        int idx = dups[k].idx;
        filsys_inode_t ip;
        if (fs->desc.ops->inode->read_inode(fs, ino, &ip))
            continue;
        if (ip.addr[idx] != blk)
            continue;
        filsys_bno_t nb;
        if (fs->desc.alloc->balloc(fs, &nb)) {
            if (!fs->quiet) printf("block %llu dup; inode=%u: out of space\n", blk, ino);
            continue;
        }
        size_t bufsz = filsys_bufsize(fs);
        uint8_t *buf = filsys_alloc(FILSYS_AL_BLOCK, bufsz, 0);
        int bad = !buf || fs->desc.ops->read_block(fs, blk, buf) ||
                  fs->desc.ops->write_block(fs, nb, buf);
        if (buf)
            filsys_free(FILSYS_AL_BLOCK, buf, bufsz);
        if (bad) {
            if (!fs->quiet) printf("block %llu dup; inode=%u: copy failed\n", blk, ino);
            continue;
        }
        ip.addr[idx] = nb;
        /* a new block is whole: give back what a tail does not use */
        uint32_t units = dups[k].units;
        if (units < full &&
            fs->desc.ops->inode->free_run(fs, nb + units, full - units))
            if (!fs->quiet) printf("block %llu dup; inode=%u: could not free the rest\n", blk, ino);
        fs->desc.ops->inode->write_inode(fs, ino, &ip);
        for (uint32_t u = 0; u < units; u++) {
            filsys_bno_t off = nb - dstart + u;
            cx.bmap[off >> 3] |= (uint8_t)(1u << (off & 7));
        }
        if (!fs->quiet) printf("block %llu dup; inode=%u: copied to %llu\n", blk, ino, nb);
        resolved++;
    }
    filsys_free(FILSYS_AL_SCRATCH, dups, cap * sizeof(*dups));

    if (!fs->quiet) printf("resolved %d/%zu duplicates; finalizing free list\n", resolved, ndup);
    fs->desc.ops->makefree(fs, &cx);
    filsys_free(FILSYS_AL_SCRATCH, cx.bmap, (nblk + 7) / 8);
    return resolved == (int)ndup && !deeper ? 0 : -1;
}

/* ---- adding bad blocks to a filesystem (fsck -l, -c) ---------------------
 *
 * As e2fsck -l and -c: blocks named bad, or found unreadable by reading every
 * block, go into the bad-block inode.  A free block is simply taken: inode 1
 * gains it and the free list is rebuilt without it (the salvage path).  A
 * block already in inode 1 is left alone.  A block in the boot block,
 * superblock or i-list cannot be given up, and one that belongs to a file
 * is not taken from it: both are reported, the file by inode, and the run
 * fails, so that the owner can copy the file elsewhere and remove it. */
static int filsys_add_badblocks_with(filsys_edition_t *fs, const filsys_bno_t *bad, uint32_t nbad,
                         int scan, int dry, filsys_check_t *rep, uint8_t *ib, filsys_inode_t *bip, filsys_chkctx_t *cx, filsys_check_t *scratch) {
    const struct filsys_ops *o = fs->desc.ops;
    memset(rep, 0, sizeof *rep);
    uint32_t badino = fs->desc.badino;
    if (!badino || fs->desc.alloc != &freelist_alloc_ops) {
        if (!fs->quiet) printf("this edition has no bad-block inode\n");
        return -ENOTSUP;
    }
    uint32_t maxino = o->maxino(fs);
    filsys_bno_t dstart = o->data_start(fs), dend = o->data_end(fs);
    if (dstart >= dend)
        return -EINVAL;
    filsys_bno_t nblk = dend - dstart;
    uint32_t bsize = fs->desc.bsize;

    /* the candidates: the list, then what will not read */
    uint32_t cap = nbad + 16, n = 0;
    filsys_bno_t *cand = filsys_alloc(FILSYS_AL_SCRATCH, (size_t)cap * sizeof *cand, 1);
    if (!cand)
        return -ENOMEM;
    for (uint32_t i = 0; i < nbad; i++)
        cand[n++] = bad[i];
    if (scan) {
        uint8_t *buf = filsys_alloc(FILSYS_AL_SCRATCH, bsize, 1);
        if (!buf) {
            filsys_free(FILSYS_AL_SCRATCH, cand, (size_t)cap * sizeof *cand);
            return -ENOMEM;
        }
        for (uint32_t b = 0; b < fs->fsize; b++) {
            if (fs->io->read(fs, buf, bsize, (off_t)b * bsize + (off_t)fs->base) == 0)
                continue;
            if (!fs->quiet) printf("block %u cannot be read\n", b);
            if (n == cap) {
                filsys_bno_t *m = filsys_alloc(FILSYS_AL_SCRATCH, (size_t)cap * 2 * sizeof *m, 1);
                if (!m)
                    break;
                memcpy(m, cand, (size_t)n * sizeof *m);
                filsys_free(FILSYS_AL_SCRATCH, cand, (size_t)cap * sizeof *cand);
                cand = m;
                cap *= 2;
            }
            cand[n++] = b;
        }
        filsys_free(FILSYS_AL_SCRATCH, buf, bsize);
    }

    memset(cx, 0, sizeof *cx);
    cx->nblk = nblk;
    cx->bmap = filsys_alloc(FILSYS_AL_SCRATCH, (nblk + 7) / 8, 1);
    cx->owner = filsys_alloc(FILSYS_AL_SCRATCH, (nblk + 1) * sizeof(uint32_t), 1);
    uint8_t *state = filsys_alloc(FILSYS_AL_SCRATCH, maxino + 1, 1);
    int rc = 0;
    filsys_bno_t *list = NULL;
    size_t list_cap = 0;
    if (!cx->bmap || !cx->owner || !state) {
        rc = -ENOMEM;
        goto out;
    }
    memset(scratch, 0, sizeof *scratch);
    own_pass(fs, maxino, state, cx, scratch, NULL);

    /* the bad-block file's present list */
    if (o->inode->read_inode(fs, badino, bip)) {
        rc = -EIO;
        goto out;
    }
    uint32_t nd = fs->desc.ndaddr, nind = fs->desc.nindir;
    list_cap = (size_t)nd + nind;
    list = filsys_alloc(FILSYS_AL_SCRATCH, list_cap * sizeof *list, 1);
    if (!list) {
        rc = -ENOMEM;
        goto out;
    }
    filsys_bno_t have = 0, ind = bip->addr[nd];
    memset(ib, 0, (V7_MAXBSIZE));
    for (uint32_t i = 0; i < nd && bip->addr[i]; i++)
        list[have++] = bip->addr[i];
    if (ind) {
        if (ind < dstart || ind >= dend || o->read_block(fs, ind, ib)) {
            if (!fs->quiet) printf("the bad-block file's indirect block %llu is unusable\n", ind);
            rc = -EIO;
            goto out;
        }
        for (uint32_t i = 0; i < nind; i++) {
            filsys_bno_t b = v7_ind_get(fs, ib, i);
            if (b)
                list[have++] = b;
        }
    }
    if (bip->mode == 0)
        bip->mode = fs->desc.ifreg;

    uint32_t added = 0;
    for (uint32_t i = 0; i < n; i++) {
        filsys_bno_t b = cand[i];
        int dup = 0;
        for (uint32_t j = 0; j < i; j++)
            dup |= cand[j] == b;
        if (dup)
            continue;
        if (b < dstart || b >= dend) {
            if (!fs->quiet) printf("bad block %llu is %s: it cannot be given up\n", b,
                   b >= dend ? "past the data area" : "in the boot block, superblock or i-list");
            rep->errors++;
            continue;
        }
        uint32_t own = cx->owner[b - dstart];
        int used = (cx->bmap[(b - dstart) >> 3] >> ((b - dstart) & 7)) & 1;
        if (used && own == badino)
            continue;   /* already listed */
        if (used) {
            if (!fs->quiet) printf("bad block %llu belongs to inode %u: copy the file and remove it, "
                   "then run again\n", b, own);
            rep->errors++;
            continue;
        }
        if (have == list_cap) {
            if (!fs->quiet) printf("bad block %llu: the bad-block file is full (%u blocks)\n", b, (unsigned)list_cap);
            rep->errors++;
            continue;
        }
        list[have++] = b;
        cx->bmap[(b - dstart) >> 3] |= (uint8_t)(1u << ((b - dstart) & 7));
        cx->owner[b - dstart] = badino;
        if (!fs->quiet) printf("bad block %llu %s the bad-block file\n", b, dry ? "would go into" : "goes into");
        added++;
    }
    rep->used_blocks = added;
    if (dry || added == 0)
        goto out;

    /* the indirect block, when the list outgrows the direct slots */
    if (have > nd && !ind) {
        for (filsys_bno_t off = nblk; off-- > 0; )
            if (!((cx->bmap[off >> 3] >> (off & 7)) & 1)) {
                ind = dstart + off;
                cx->bmap[off >> 3] |= (uint8_t)(1u << (off & 7));
                break;
            }
        if (!ind) {
            if (!fs->quiet) printf("no free block for the bad-block file's indirect block\n");
            rc = -ENOSPC;
            goto out;
        }
    }
    memset(bip->addr, 0, sizeof bip->addr);
    for (uint32_t i = 0; i < have && i < nd; i++)
        bip->addr[i] = list[i];
    if (have > nd) {
        memset(ib, 0, bsize);
        for (uint32_t i = nd; i < have; i++)
            v7_ind_put(fs, ib, i - nd, list[i]);
        if (o->write_block(fs, ind, ib)) {
            rc = -EIO;
            goto out;
        }
        bip->addr[nd] = ind;
    }
    bip->size = (uint64_t)have * bsize;
    if (o->inode->write_inode(fs, badino, bip)) {
        rc = -EIO;
        goto out;
    }
    /* the free list, rebuilt from the used map, no longer holds them */
    o->makefree(fs, cx);
    fs->fmod = 1;
out:
    if (list)
        filsys_free(FILSYS_AL_SCRATCH, list, list_cap * sizeof *list);
    if (state)
        filsys_free(FILSYS_AL_SCRATCH, state, maxino + 1);
    if (cx->owner)
        filsys_free(FILSYS_AL_SCRATCH, cx->owner, (nblk + 1) * sizeof(uint32_t));
    if (cx->bmap)
        filsys_free(FILSYS_AL_SCRATCH, cx->bmap, (nblk + 7) / 8);
    filsys_free(FILSYS_AL_SCRATCH, cand, (size_t)cap * sizeof *cand);
    if (rc == 0 && rep->errors)
        rc = -1;
    return rc;
}

int filsys_add_badblocks(filsys_edition_t *fs, const filsys_bno_t *bad, uint32_t nbad,
                         int scan, int dry, filsys_check_t *rep) {
    struct { uint8_t ib[V7_MAXBSIZE]; filsys_inode_t bip; filsys_chkctx_t cx; filsys_check_t scratch; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = filsys_add_badblocks_with(fs, bad, nbad, scan, dry, rep, b->ib, &b->bip, &b->cx, &b->scratch);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}
