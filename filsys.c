/* filsys.c - version-agnostic access layer for Research Unix filesystem
 * images.  Dispatches through the per-edition filsys_ops vtable; this is the
 * behind both mount.filsys (FUSE) and the standalone tools.
 *
 * An edition is described by a filsys_desc_t (constants + mode conversion,
 * in filsys_format.c) and a filsys_ops vtable (operations).  filsys_getformat()
 * is the single lookup: adding a format is a new descriptor row, not another
 * arm of a dozen `== FILSYS_` switches here.
 *
 * SPDX-License-Identifier: ISC
 */
#ifndef _KERNEL   /* libc's visibility; in a kernel it would hide the BSD types */
#define _XOPEN_SOURCE 700   /* POSIX 2008 and the S_IF* names, which the BSDs keep for X/Open */
#endif

#include "ffs.h"
#include "filsys.h"
#include "filsys_ops.h"
#include "check.h"
#include "v1fs.h"
#include "v7fs.h"
#include "pdp7fs.h"
#include "instrument.h"

#include "filsys_sys.h"

struct filsys {
    int only_readonly;   /* opened on a tie: see filsys_only_readonly */
    const struct filsys_ops *ops;
    const struct filsys_dir_ops *dir;      /* fs->ops->dir, cached at open */
    const struct filsys_inode_ops *inode;  /* fs->ops->inode, cached at open */
    filsys_edition_t *fs;                  /* backend state (filsys_edition_t / v1fs_t / p7fs_t);
                                             * its .desc is the one authoritative descriptor */
    int ver;
    uid_t uid;                 /* reported ownership (default: the mounting user) */
    gid_t gid;
    int readonly;
    int disk_owners;           /* report the inode's uid and gid instead */
};

/* ---- mode conversion ----------------------------------------------------- */

/* The V6/V7/BSD211 family derives every mode operation from the ifmt/ifdir/...
 * constants in the descriptor, so its fn-ptr slots are NULL and these wrappers
 * fall through to the shared logic below.  V1 and PDP-7 supply their own (in
 * filsys_format.c). */
static mode_t mode_to_posix(const filsys_edition_t *f, const filsys_inode_t *ip) {
    if (f->desc.to_posix_mode)
        return f->desc.to_posix_mode(f, ip);
    mode_t m = ip->mode & 07777;
    uint32_t t = ip->mode & f->desc.ifmt;
    if (t == f->desc.ifdir)
        m |= S_IFDIR;
    else if (t == f->desc.ifchr || (f->desc.ifmpc && t == f->desc.ifmpc))
        m |= S_IFCHR;
    else if (t == f->desc.ifblk || (f->desc.ifmpb && t == f->desc.ifmpb))
        m |= S_IFBLK;
    else if (f->desc.iflnk && t == f->desc.iflnk)
        m |= S_IFLNK;
    else if (f->desc.ifsock && t == f->desc.ifsock)
        m |= S_IFSOCK;
    else if (f->desc.ififo && t == f->desc.ififo)
        m |= S_IFIFO;
    else
        m |= S_IFREG;   /* V6: regular file = type 0 */
    return m;
}
static int mode_is_dir(const filsys_edition_t *f, const filsys_inode_t *ip) {
    if (f->desc.is_dir)
        return f->desc.is_dir(f, ip);
    return (ip->mode & f->desc.ifmt) == f->desc.ifdir;
}
static int mode_is_device(const filsys_edition_t *f, const filsys_inode_t *ip) {
    if (f->desc.is_device)
        return f->desc.is_device(f, ip);
    uint32_t t = ip->mode & f->desc.ifmt;
    return t == f->desc.ifchr || t == f->desc.ifblk ||
           (f->desc.ifmpc && t == f->desc.ifmpc) || (f->desc.ifmpb && t == f->desc.ifmpb);
}
static uint32_t mode_to_disk(const filsys_edition_t *f, mode_t m, int type) {
    if (f->desc.to_disk_mode)
        return f->desc.to_disk_mode(f, m, type);
    /* `iallocated` is V6's IALLOC: the editions whose regular-file type is 0
     * still need a bit that distinguishes a live inode from a free one, or the
     * allocator hands the new inode straight back out. */
    uint32_t base = (uint32_t)(m & 07777) | f->desc.iallocated;
    switch (type) {
    case FILSYS_FT_DIR: return base | f->desc.ifdir;
    case FILSYS_FT_CHR: return base | f->desc.ifchr;
    case FILSYS_FT_BLK: return base | f->desc.ifblk;
    case FILSYS_FT_LNK: return base | f->desc.iflnk;
    case FILSYS_FT_FIFO: return base | f->desc.ififo;
    default:            return f->desc.ifreg ? (base | f->desc.ifreg) : base;
    }
}
static uint32_t mode_chmod(const filsys_edition_t *f, uint32_t old, mode_t m) {
    if (f->desc.chmod_mode)
        return f->desc.chmod_mode(f, old, m);
    /* Replace the permission bits and preserve everything else.  Masking with
     * ifmt instead would drop the structural flags that live outside it -- V6's
     * ILARG most damagingly, which reinterprets addr[] as indirect blocks, so a
     * chmod on a large file silently changed which data it named. */
    (void)f;
    return (old & ~(uint32_t)07777) | ((uint32_t)m & 07777);
}

/* The on-disk uid/gid is 16-bit; a modern uid like 70000 would silently wrap
 * to 4464 on create.  Reject rather than truncate (mknod already does this for
 * major/minor). */
static int uidgid_fit(const filsys_t *fs, uid_t uid, gid_t gid) {
    uint32_t max = fs->fs->desc.uid_max ? fs->fs->desc.uid_max : INT16_MAX;
    return (uid > max || gid > max) ? -EINVAL : 0;
}

/* ---- dispatch (internal): forward through the backend ops table ---------- */

static int read_inode(filsys_t *fs, uint32_t ino, filsys_inode_t *ip) {
    return fs->inode->read_inode(fs->fs, ino, ip);
}
static int write_inode(filsys_t *fs, uint32_t ino, const filsys_inode_t *ip) {
    return fs->inode->write_inode(fs->fs, ino, ip);
}
static int ialloc(filsys_t *fs, uint32_t *ino) {
    return fs->ops->ialloc(fs->fs, ino);
}
static void ifree(filsys_t *fs, uint32_t ino) {
    fs->ops->ifree(fs->fs, ino);
}
static int itrunc(filsys_t *fs, filsys_inode_t *ip, filsys_blklist_t **bl) {
    *bl = filsys_blklist_new();
    if (!*bl)
        return -ENOMEM;
    filsys_instr_truncate(ip->ino);
    return filsys_itrunc(fs->fs, ip, *bl);
}
static int itrunc_from(filsys_t *fs, filsys_inode_t *ip, filsys_bno_t first_blk,
                       filsys_blklist_t **bl) {
    *bl = filsys_blklist_new();
    if (!*bl)
        return -ENOMEM;
    return filsys_itrunc_from(fs->fs, ip, first_blk, *bl);
}
static ssize_t file_read(filsys_t *fs, filsys_inode_t *ip, uint8_t *buf, size_t sz, off_t off) {
    return filsys_file_read(fs->fs, ip, buf, sz, off);
}
static ssize_t file_write(filsys_t *fs, filsys_inode_t *ip, const uint8_t *buf, size_t sz, off_t off) {
    return filsys_file_write(fs->fs, ip, buf, sz, off);
}
static int dir_lookup(filsys_t *fs, filsys_inode_t *ip, const char *name, uint32_t *ino) {
    /* A file's data read as directory entries would hand back inode numbers
     * from whatever bytes it holds. */
    if (!mode_is_dir(fs->fs, ip))
        return -ENOTDIR;
    return fs->dir->dir_lookup(fs->fs, ip, name, ino);
}
static int dir_add(filsys_t *fs, filsys_inode_t *ip, uint32_t ino, const char *name) {
    int rc = fs->dir->dir_add(fs->fs, ip, ino, name);
    if (rc == 0)
        filsys_instr_dir_add(ip->ino, name, ino);
    return rc;
}
static int dir_remove(filsys_t *fs, filsys_inode_t *ip, const char *name) {
    int rc = fs->dir->dir_remove(fs->fs, ip, name);
    if (rc == 0)
        filsys_instr_dir_remove(ip->ino, name);
    return rc;
}
static int bmap(filsys_t *fs, filsys_inode_t *ip, filsys_bno_t lbn, int create, filsys_bno_t *bno) {
    return fs->inode->bmap(fs->fs, ip, lbn, create, bno);
}

void filsys_time_limits(filsys_t *fs, int64_t *min, int64_t *max,
                        uint32_t *gran) {
    if (fs->ver == FILSYS_UFS1 || fs->ver == FILSYS_UFS2) {
        ffs_time_limits(fs->fs, min, max, gran);
        return;
    }
    *min = 0;
    *max = fs->ver == FILSYS_V1 ? 0xffffffffu / 60 : 0xffffffffu;
    *gran = 1000000000u;
}

/* The time now as this volume can hold it. */
static int64_t now_on(filsys_t *fs, uint32_t *nsec) {
    int64_t now = filsys_clock(nsec);
    if (fs->ver == FILSYS_UFS1 || fs->ver == FILSYS_UFS2)
        *nsec -= *nsec % ffs_time_grain(fs->fs);
    else
        *nsec = 0;
    return now;
}

static void changed_now(filsys_t *fs, filsys_inode_t *ip) {
    ip->ctime = now_on(fs, &ip->ctime_nsec);
}

/* A change to what a file holds, or to what a directory lists, moves the
 * inode's modify and change times; one to its links only, the change time. */
static int touch(filsys_t *fs, uint32_t ino, int modified) {
    filsys_inode_t ip;
    int rc = read_inode(fs, ino, &ip);
    if (rc) return rc;
    uint32_t ns;
    int64_t now = now_on(fs, &ns);
    if (ip.ctime == now && ip.ctime_nsec == ns &&
        (!modified || (ip.mtime == now && ip.mtime_nsec == ns)))
        return 0;
    ip.ctime = now;
    ip.ctime_nsec = ns;
    if (modified) {
        ip.mtime = now;
        ip.mtime_nsec = ns;
    }
    return write_inode(fs, ino, &ip);
}

/* Largest file the selected edition can address, in bytes. */
/* May this inode not be given another link?  The limit is what the on-disk
 * count can hold, or for the byte formats V6's own refusal at 127. */
static int links_full(const filsys_t *fs, const filsys_inode_t *ip) {
    return ip->nlink >= (int32_t)fs->fs->desc.link_max;
}

static uint64_t maxfile(const filsys_t *fs) {
    return fs->ops->max_file(&fs->fs->desc);
}

/* Tear an inode down in the one safe order: truncate its blocks, persist the
 * cleared inode, release the collected blocks, and return the number to the
 * allocator.  The block free is gated on the clear persisting, so a crash never
 * leaves a free inode still referenced (class D); a failed truncate or clear
 * leaves the inode allocated and its blocks referenced -- a recoverable leak
 * (B), not aliasing.  `ip` is the inode's decoded state and is left cleared on
 * success. */
static int inode_destroy(filsys_t *fs, uint32_t ino, filsys_inode_t *ip) {
    filsys_blklist_t *bl = NULL;
    int rc = itrunc(fs, ip, &bl);
    if (rc) {
        filsys_blklist_discard(bl);
        return rc;
    }
    ip->mode = 0;
    rc = write_inode(fs, ino, ip);
    if (rc) {
        filsys_blklist_discard(bl);   /* inode not persisted: blocks stay referenced */
        return rc;
    }
    filsys_blklist_release(bl);       /* cleared inode persisted: drop ownership */
    rc = filsys_blklist_drain(fs->fs, bl);
    ifree(fs, ino);
    return rc;    /* the inode is gone either way */
}

/* Free an orphaned inode (nlink 0, left behind by a deferred unlink/rename):
 * re-read it by number and tear down its blocks and inode. */
int filsys_free_ino(filsys_t *fs, uint32_t ino) {
    filsys_inode_t ip;
    if (read_inode(fs, ino, &ip))
        return -EIO;
    return inode_destroy(fs, ino, &ip);
}

/* ---- public API ---------------------------------------------------------- */

/* Advisory byte-range lock over one filesystem's extent within the image, so
 * two read-write mounts of the same extent can't hand out the same block (the
 * silent, persistent corruption case).  Only a read-write mount takes a lock
 * (an OFD write lock); a read-only mount takes none but warns if a write lock
 * is already held there.  Nested mounts (root at offset 0, /usr at offset N)
 * hold disjoint extents and coexist.  OFD, not POSIX record locks, so the lock
 * isn't dropped when any descriptor of the file is closed.  Advisory: it does
 * not stop simh, which does not participate. */
static int lock_image(filsys_t *fs, const char *path, uint64_t offset) {
    uint64_t start = offset;
    /* fsize counts fragments where there are fragments */
    uint64_t len = (uint64_t)fs->fs->fsize *
                   (fs->fs->ffs.fsize ? fs->fs->ffs.fsize : fs->fs->desc.bsize);
    /* A slice of a labelled disk need not be contiguous on the image (the
     * UNIX PC skips a spare sector per track): lock the physical span its
     * transport covers.  Another slice of the same disk does not overlap it. */
    if (fs->fs->io && fs->fs->io->span) {
        if (fs->fs->io->span(fs->fs, &start, &len))
            return -EINVAL;
    }
    return filsys_host_lock(fs->fs->fd, fs->readonly, start, len, path);
}

/* Right-size the free-list caches from the descriptor (refactoring 4).  The old
 * freelist_state embedded free[946]/inode[100] inline, so every mount carried the
 * V9 worst case; now the two arrays are heap-sized from nicfree/nicinod.  A
 * nicfree/nicinod of 0 (V1/PDP-7, which use a bitmap or a word-addressed head)
 * leaves the pointer NULL and unallocated. */
int filsys_fl_alloc(filsys_edition_t *fs, const filsys_desc_t *desc) {
    if (desc->nicfree) {
        fs->fl.free = filsys_alloc(FILSYS_AL_MOUNT, desc->nicfree * sizeof *fs->fl.free, 1);
        if (!fs->fl.free)
            return -ENOMEM;
    }
    if (desc->nicinod) {
        fs->fl.inode = filsys_alloc(FILSYS_AL_MOUNT, desc->nicinod * sizeof *fs->fl.inode, 1);
        if (!fs->fl.inode) {
            filsys_free(FILSYS_AL_MOUNT, fs->fl.free, desc->nicfree * sizeof *fs->fl.free);
            fs->fl.free = NULL;
            return -ENOMEM;
        }
    }
    return 0;
}

void *filsys_scratch(filsys_edition_t *fs, int slot, size_t n) {
    if (fs->scratch[slot].n < n) {
        filsys_free(FILSYS_AL_BLOCK, fs->scratch[slot].p, fs->scratch[slot].n);
        fs->scratch[slot].p = filsys_alloc(FILSYS_AL_BLOCK, n, 0);
        fs->scratch[slot].n = fs->scratch[slot].p ? (uint32_t)n : 0;
    }
    return fs->scratch[slot].p;
}

void filsys_say(filsys_edition_t *fs, const char *fmt, ...) {
    if (fs->quiet)
        return;
    /* without memory for it the format itself is better than silence */
    const char *text = fmt;
    char *buf = filsys_scratch(fs, SC_SAY_TEXT, FILSYS_SAY_LEN);
    if (buf) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, FILSYS_SAY_LEN, fmt, ap);
        va_end(ap);
        text = buf;
    }
    if (fs->report)
        fs->report(fs->report_arg, text);
    else
        filsys_host_report(NULL, text);
}

void filsys_scratch_free(filsys_edition_t *fs) {
    for (int i = 0; i < FILSYS_NSLOT; i++) {
        filsys_free(FILSYS_AL_BLOCK, fs->scratch[i].p, fs->scratch[i].n);
        fs->scratch[i].p = NULL;
        fs->scratch[i].n = 0;
    }
}

void filsys_fl_free(filsys_edition_t *fs) {
    filsys_scratch_free(fs);
    filsys_free(FILSYS_AL_MOUNT, fs->fl.free, fs->desc.nicfree * sizeof *fs->fl.free);
    filsys_free(FILSYS_AL_MOUNT, fs->fl.inode, fs->desc.nicinod * sizeof *fs->fl.inode);
    fs->fl.free = NULL;
    fs->fl.inode = NULL;
}

static void open_discard(filsys_t *fs, const filsys_desc_t *fmt) {
    if (fs->fs) {
        if (fs->fs->io_state) {   /* a transport is bound; a slice's fd is ours */
            filsys_io_release(fs->fs);
            filsys_host_detach(fs->fs);
        }
        filsys_fl_free(fs->fs);
        filsys_free(FILSYS_AL_MOUNT, fs->fs, fmt->state_size);
    }
    filsys_free(FILSYS_AL_MOUNT, fs, sizeof *fs);
}

/* The mount's two structures, with the free-list caches sized for fmt. */
static int open_new(filsys_t **out, int edition, const filsys_desc_t *fmt,
                    uid_t uid, gid_t gid, int readonly) {
    filsys_t *fs = filsys_alloc(FILSYS_AL_MOUNT, sizeof(*fs), 1);
    if (!fs)
        return -ENOMEM;
    fs->ver = edition;
    fs->ops = fmt->ops;
    fs->dir = fmt->ops->dir;
    fs->inode = fmt->ops->inode;
    fs->uid = uid;
    fs->gid = gid;
    fs->readonly = readonly;
    fs->fs = filsys_alloc(FILSYS_AL_MOUNT, fmt->state_size, 1);
    if (!fs->fs) {
        filsys_free(FILSYS_AL_MOUNT, fs, sizeof(*fs));
        return -ENOMEM;
    }
    int rc = filsys_fl_alloc(fs->fs, fmt);
    if (rc) {
        filsys_free(FILSYS_AL_MOUNT, fs->fs, fmt->state_size);
        filsys_free(FILSYS_AL_MOUNT, fs, sizeof(*fs));
        return rc;
    }
    *out = fs;
    return 0;
}

/* Resolve the byte order, apply the word packing and open the edition (through
 * `via`'s transport when one is bound).  On failure fs is freed. */
static int open_edition(filsys_t *fs, filsys_desc_t *fmt, const char *path,
                        int readonly, uint64_t offset, const char *packing,
                        const char *arch, int force, const char **errmsg,
                        filsys_edition_t *via) {
    int rc = filsys_resolve_byteorder(fmt, path, offset, arch, force, errmsg, via);
    if (rc) {
        open_discard(fs, fmt);
        return rc;
    }
    if (packing && fmt->word) {   /* packing applies only to word-addressed editions */
        const word_codec_t *wc = filsys_word_codec_by_name(packing);
        if (!wc) {
            open_discard(fs, fmt);
            return -EINVAL;
        }
        fmt->word = wc;
    }
    rc = fs->ops->open(fs->fs, path, readonly, fmt, offset);
    if (rc) {
        if (fmt->system && fs->fs->ffs.ruled_out && errmsg)
            *errmsg = "the volume's format rules out the system named";
        /* v7fs_open closes the fd and releases the transport on failure. */
        filsys_fl_free(fs->fs);
        filsys_free(FILSYS_AL_MOUNT, fs->fs, fmt->state_size);
        filsys_free(FILSYS_AL_MOUNT, fs, sizeof(*fs));
        return rc;
    }
    return 0;
}

/* A read-write open is dirty until a clean close clears s_fmod (see the
 * backends' close); stamp it now so a crash before close is flagged.  If the
 * dirty stamp itself can't be persisted, refuse the open -- otherwise a crash
 * before the first flush would leave s_fmod clear and fsck -p would skip the
 * damaged filesystem.  On failure fs is closed and freed. */
static int open_dirty(filsys_t *fs, const filsys_desc_t *fmt) {
    if (fs->readonly || !fs->ops->mark_dirty)
        return 0;
    int rc = fs->ops->mark_dirty(fs->fs);
    if (rc) {
        fs->ops->close(fs->fs);
        filsys_fl_free(fs->fs);
        filsys_free(FILSYS_AL_MOUNT, fs->fs, fmt->state_size);
        filsys_free(FILSYS_AL_MOUNT, fs, sizeof(*fs));
    }
    return rc;
}

/* The system named for a UFS volume, put in the descriptor before the open, so
 * that nothing is judged, written or refused without it. */
static int name_system(filsys_desc_t *fmt, const char *system,
                       const char **errmsg) {
    if (!system)
        return 0;
    const char *why = NULL;
    int fl = ffs_system_by_name(system);
    if (fl < 0)
        why = "no such system";
    else if (!fmt->is_ufs)
        why = "a system is named for a UFS volume alone";
    if (why) {
        if (errmsg)
            *errmsg = why;
        return -EINVAL;
    }
    fmt->system = (uint8_t)fl;
    return 0;
}

static int open_disk(filsys_t **out, int edition, const char *path, int readonly,
                     uint64_t offset, uid_t uid, gid_t gid, const char *packing,
                     const char *arch, int force, const filsys_geom_t *geom,
                     int no_lock, const char **errmsg, int slice, const char *label,
                     int probe, const char *system) {
    int sliced = slice != FILSYS_SLICE_NONE;
    if (sliced && offset != 0) {
        if (errmsg)
            *errmsg = "slice= cannot be combined with offset=";
        return -EINVAL;
    }
    filsys_desc_t fmt = filsys_getformat(edition);
    if (!fmt.ops)
        return -EINVAL;
    int named = name_system(&fmt, system, errmsg);
    if (named)
        return named;
    if (sb_is_v8(&fmt)) {
        filsys_geom_t g = { 0, -1, NULL };
        if (geom)
            g = *geom;
        if (!force && probe)
            filsys_host_probe_geom(&g, edition, path, offset, slice, label);
        int rc = filsys_apply_geom(&fmt, edition, &g, errmsg);
        if (rc)
            return rc;
    }
    filsys_t *fs;
    int rc = open_new(&fs, edition, &fmt, uid, gid, readonly);
    if (rc)
        return rc;
    /* Bind before the byte-order probe and the superblock read.  fsck does
     * not come through here; it binds on its own open path. */
    if (sliced) {
        fs->fs->readonly = readonly;
        rc = filsys_host_attach(fs->fs, path, readonly);
        if (rc) {
            open_discard(fs, &fmt);
            return rc;
        }
        fs->fs->label = label;
        rc = filsys_label_bind(fs->fs, slice, errmsg);
        if (rc) {
            filsys_host_detach(fs->fs);
            open_discard(fs, &fmt);
            return rc;
        }
    }
    rc = open_edition(fs, &fmt, path, readonly, offset, packing, arch, force,
                      errmsg, sliced ? fs->fs : NULL);
    if (rc)
        return rc;
    if (!no_lock) {
        rc = lock_image(fs, path, offset);
        if (rc) {
            fs->ops->close(fs->fs);
            filsys_fl_free(fs->fs);
            filsys_free(FILSYS_AL_MOUNT, fs->fs, fmt.state_size);
            filsys_free(FILSYS_AL_MOUNT, fs, sizeof(*fs));
            return rc;
        }
    }
    rc = open_dirty(fs, &fmt);
    if (rc)
        return rc;
    *out = fs;
    return 0;
}

int filsys_open_disk(filsys_t **out, int edition, const char *path, int readonly,
                     uint64_t offset, uid_t uid, gid_t gid, const char *packing,
                     const char *arch, int force, const filsys_geom_t *geom,
                     int no_lock, const char **errmsg, int slice, const char *label) {
    return open_disk(out, edition, path, readonly, offset, uid, gid, packing, arch,
                     force, geom, no_lock, errmsg, slice, label, 1, NULL);
}

int filsys_open_disk_system(filsys_t **out, int edition, const char *path,
                            int readonly, uint64_t offset, uid_t uid, gid_t gid,
                            const char *packing, const char *arch, int force,
                            const filsys_geom_t *geom, int no_lock,
                            const char **errmsg, int slice, const char *label,
                            const char *system) {
    return open_disk(out, edition, path, readonly, offset, uid, gid, packing, arch,
                     force, geom, no_lock, errmsg, slice, label, 1, system);
}

/* "could be v7|sysiii" and what follows from it, kept for the caller */
static const char *tie_say(const char *which, const char *then) {
    char *buf = filsys_text(FILSYS_TEXT_TIE);
    snprintf(buf, FILSYS_TEXT_LEN, "could be %s%s", which, then);
    return buf;
}

/* Whether a file on the volume reads differently in the editions tied. */
int filsys_tie_shows(filsys_t *k, int tie) {
    filsys_edition_t *fs = k->fs;
    uint32_t max = fs->desc.ops->maxino(fs);
    for (uint32_t ino = 1; ino <= max; ino++) {
        filsys_inode_t ip;
        if (k->inode->read_inode(fs, ino, &ip) || !ip.mode)
            continue;
        uint32_t t = ip.mode & fs->desc.ifmt;
        /* V9 and V10 repurpose sticky bit 01000 as ICONC and hide setuid/setgid */
        if (tie == FILSYS_TIE_MODES && (ip.mode & V8_ICONC))
            return 1;
        /* a FIFO is System III's alone, a multiplexed file V7's and 32V's */
        if (tie == FILSYS_TIE_SUPER &&
            (t == V7_IFIFO || t == V7_IFMPC || t == V7_IFMPB))
            return 1;
    }
    return 0;
}

int filsys_only_readonly(const filsys_t *fs) {
    return fs->only_readonly;
}

/* ---- which edition a volume is -----------------------------------------
 * The one judgement, for the drivers and the tools alike.  The probes only
 * name candidates.  Where there is more than one, each is opened read-only and
 * walked whole: a reading with inodes its edition never writes, or with more
 * faults, gives way to a better one. */

int filsys_unsafe_tie(const filsys_detect_t *det, int writing) {
    return det->tie != FILSYS_TIE_NONE && det->neditions > 1 &&
           (det->tie < 0 || det->differs || (det->tie == FILSYS_TIE_SUPER && writing));
}

typedef struct {
    uint64_t impossible[FILSYS_CANDIDATES], faults[FILSYS_CANDIDATES];
    uint8_t ok[FILSYS_CANDIDATES];
} walked_t;

/* Walk c[0..n) and keep, in place, those nothing better is among.  Returns how
 * many stand.  One that could not be walked for want of means rules nothing
 * out, so then all that open stand. */
static int eliminate(filsys_detect_t *c, int n, uint64_t hint,
                     filsys_opener_t opener, void *ctx, walked_t *w) {
    int unwalked = 0, any_ok = 0, magic_ok = 0;
    for (int i = 0; i < n; i++) {
        filsys_t *k = NULL;
        int rc = opener(ctx, &k, &c[i]);
        w->ok[i] = !rc;
        if (rc == -ENOMEM)
            unwalked = 1;
        if (rc)
            continue;
        any_ok = 1;
        if (filsys_faults(k, &w->impossible[i], &w->faults[i]))
            unwalked = 1;
        (void)filsys_close(k);
        if (c[i].conf == FILSYS_PROBE_MAGIC && w->impossible[i] == 0)
            magic_ok = 1;
    }
    if (!any_ok)
        return n;
    /* A valid magic match outranks non-magic readings before doubt or totals
     * are compared (UFS, V6 and V8 have no free-list s_tfree agreement score). */
    int use_magic = !unwalked && magic_ok;
    int best = -1;
    uint64_t best_imp = 0, best_err = 0, best_pen = 0;
    for (int i = 0; i < n; i++) {
        if (!w->ok[i])
            continue;
        if (use_magic && !(c[i].conf == FILSYS_PROBE_MAGIC && w->impossible[i] == 0))
            continue;
        uint64_t imp = w->impossible[i];
        uint64_t err = w->faults[i] / 64;
        uint64_t pen = w->faults[i] % 64;
        if (best < 0 || imp < best_imp || (imp == best_imp && err < best_err)) {
            best = i;
            best_imp = imp;
            best_err = err;
            best_pen = pen;
        } else if (imp == best_imp && err == best_err && pen < best_pen) {
            best_pen = pen;
        }
    }
    /* A label that names a type settles it among readings with no more faults
     * than any other, whatever the doubt or totals say (filsys_faults). */
    uint64_t named = 0;
    for (int i = 0; best >= 0 && !unwalked && i < n; i++) {
        if (!w->ok[i])
            continue;
        if (use_magic && !(c[i].conf == FILSYS_PROBE_MAGIC && w->impossible[i] == 0))
            continue;
        if (((hint >> c[i].edition) & 1) &&
            w->impossible[i] == best_imp &&
            w->faults[i] / 64 == best_err)
            named |= 1ull << i;
    }
    int kept = 0;
    for (int i = 0; i < n; i++) {     /* kept <= i: in place */
        if (!w->ok[i])
            continue;
        if (use_magic && !(c[i].conf == FILSYS_PROBE_MAGIC && w->impossible[i] == 0))
            continue;
        if (unwalked ||
            (named ? (int)((named >> i) & 1)
                   : (w->impossible[i] == best_imp &&
                      w->faults[i] / 64 == best_err &&
                      w->faults[i] % 64 == best_pen)))
            c[kept++] = c[i];
    }
    return kept;
}

int filsys_identify(filsys_detect_t *det, filsys_detect_t *c, int n, int filter,
                    uint64_t hint, filsys_opener_t opener, void *ctx) {
    if (filter != FILSYS_UNIX) {
        int kept = 0;
        for (int i = 0; i < n; i++)
            if (c[i].edition == filter) {
                c[kept] = c[i];
                c[kept++].neditions = 0;
            }
        n = kept;
    }
    if (!n)
        return -ENOENT;
    if (n > 1) {
        walked_t *w = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *w, 1);
        if (!w)
            return -ENOMEM;
        n = eliminate(c, n, hint, opener, ctx, w);
        filsys_free(FILSYS_AL_SCRATCH, w, sizeof *w);
        *det = c[0];
        det->neditions = 0;
        for (int i = 0; i < n; i++) {
            int seen = 0;
            for (int k = 0; k < det->neditions; k++)
                seen |= det->editions[k] == c[i].edition;
            if (!seen)
                det->editions[det->neditions++] = c[i].edition;
        }
        det->tie = filsys_detect_tie(c, n, NULL);
    } else {
        *det = c[0];
        det->tie = FILSYS_TIE_NONE;
    }
    det->differs = det->tie != FILSYS_TIE_NONE;
    /* several systems could have made a UFS volume, and a tie may be one that
     * no file on it shows: open it to see */
    if (det->tie > FILSYS_TIE_NONE || (det->systems & (det->systems - 1))) {
        filsys_t *k = NULL;
        if (!opener(ctx, &k, det)) {
            if (det->tie > FILSYS_TIE_NONE)
                det->differs = filsys_tie_shows(k, det->tie);
            unsigned left = filsys_systems(k);
            if (left)
                det->systems = (uint8_t)left;
            (void)filsys_close(k);
        }
    }
    return 0;
}

/* Open `edition` on a transport, with the geometry `found`. */
static int open_io_as(filsys_t **out, int edition, const filsys_geom_t *found,
                      const filsys_io_t *io, void *io_state, uint64_t size,
                      int readonly, uid_t uid, gid_t gid, const char *arch,
                      int force, const char **errmsg, const char *system,
                      const char *packing) {
    filsys_desc_t fmt = filsys_getformat(edition);
    if (!fmt.ops) {
        if (errmsg)
            *errmsg = "unknown edition";
        return -EINVAL;
    }
    int named = name_system(&fmt, system, errmsg);
    if (named)
        return named;
    if (sb_is_v8(&fmt)) {
        int grc = filsys_apply_geom(&fmt, edition, found, errmsg);
        if (grc)
            return grc;
    }
    filsys_t *fs;
    int rc = open_new(&fs, edition, &fmt, uid, gid, readonly);
    if (rc)
        return rc;
    fs->fs->readonly = readonly;
    fs->fs->fd = -1;
    fs->fs->io = io;
    fs->fs->io_state = io_state;
    fs->fs->imgsize = size;
    rc = open_edition(fs, &fmt, NULL, readonly, 0, packing, arch, force, errmsg,
                      fs->fs);
    if (rc)
        return rc;
    rc = open_dirty(fs, &fmt);
    if (rc)
        return rc;
    *out = fs;
    return 0;
}

typedef struct {
    filsys_io_t io;
    void *io_state;
    uint64_t size;
    const char *system;         /* the system named, or NULL */
} transport_t;

static int open_candidate(void *ctx, filsys_t **out, const filsys_detect_t *c) {
    const transport_t *t = ctx;
    filsys_geom_t geom = { c->blocksize, c->freemap, (char *)c->byteorder };
    /* The system named spares a UFS candidate the walk for its system.  One it
     * cannot be is still judged as a volume: the last open refuses it. */
    if (t->system && filsys_getformat(c->edition).is_ufs) {
        int rc = open_io_as(out, c->edition, &geom, &t->io, t->io_state, t->size,
                            1, 0, 0, c->arch, 0, NULL, t->system, c->packing);
        if (rc != -EPERM)
            return rc;
    }
    return open_io_as(out, c->edition, &geom, &t->io, t->io_state, t->size, 1, 0, 0,
                      c->arch, 0, NULL, NULL, c->packing);
}

/* What a mount needs to judge a volume, too large for a kernel's stack. */
typedef struct {
    filsys_detect_t c[FILSYS_CANDIDATES], det;
    transport_t t;
} judge_t;

int filsys_open_io(filsys_t **out, int edition, const filsys_io_t *io,
                   void *io_state, uint64_t size, int readonly, uid_t uid,
                   gid_t gid, const char *arch, int force, const char **errmsg) {
    return filsys_open_io_system(out, edition, io, io_state, size, readonly, uid,
                                 gid, arch, force, errmsg, NULL);
}

int filsys_open_io_system(filsys_t **out, int edition, const filsys_io_t *io,
                          void *io_state, uint64_t size, int readonly, uid_t uid,
                          gid_t gid, const char *arch, int force,
                          const char **errmsg, const char *system) {
    if (!io || !io->read || !io_state)
        return -EINVAL;
    /* "unix": look at the volume.  Where several editions fit it, it is taken
     * only if taking the wrong one could neither damage it nor misread it.  For
     * the V8 family, whose block size, free space form and byte order the
     * edition does not fix, and the PDP-7, whose word packing it does not, look
     * in any case. */
    filsys_geom_t found = { 0, -1, NULL };
    int any = edition == FILSYS_UNIX, only_readonly = 0;
    const char *packing = NULL;
    if (any || (!force && filsys_getformat(edition).detect_geom)) {
        judge_t *j = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *j, 1);
        if (!j)
            return -ENOMEM;
        j->t.io = *io;
        j->t.io.release = NULL;     /* the transport stays the mount's */
        j->t.io_state = io_state;
        j->t.size = size;
        j->t.system = system && ffs_system_by_name(system) >= 0 ? system : NULL;
        int n = filsys_detect_all_via(j->c, FILSYS_CANDIDATES, io, -1, io_state,
                                      size, 0, size);
        int rc = filsys_identify(&j->det, j->c, n, edition, 0, open_candidate, &j->t);
        const char *why = NULL;
        if (rc) {
            if (any)
                why = rc == -ENOMEM ? "out of memory"
                                    : "no filesystem recognised at this offset";
        } else if (any && filsys_unsafe_tie(&j->det, !readonly)) {
            char names[96];
            (void)filsys_detect_editions(&j->det, names, sizeof names);
            why = tie_say(names,
                          j->det.tie < 0 ? ""
                          : j->det.differs ? ", and files on it read differently: "
                                             "name the edition"
                                           : ", which write the superblock differently: "
                                             "name the edition, or mount read-only");
        } else {
            only_readonly = j->det.tie == FILSYS_TIE_SUPER;
            edition = j->det.edition;
            found.blocksize = j->det.blocksize;
            found.freemap = j->det.freemap;
            found.byteorder = (char *)j->det.byteorder;
            packing = j->det.packing;
            if (any && !arch)
                arch = j->det.arch;
        }
        filsys_free(FILSYS_AL_SCRATCH, j, sizeof *j);
        if (why) {
            if (errmsg)
                *errmsg = why;
            return -EINVAL;
        }
    }
    int rc = open_io_as(out, edition, &found, io, io_state, size, readonly, uid,
                        gid, arch, force, errmsg, system, packing);
    if (!rc)
        (*out)->only_readonly = only_readonly;
    return rc;
}

int filsys_open_found(filsys_t **out, const filsys_detect_t *c, const char *path,
                      uint64_t offset, int slice, const char *label, uid_t uid,
                      gid_t gid) {
    filsys_geom_t geom = { c->blocksize, c->freemap, (char *)c->byteorder };
    const char *err = NULL;
    return open_disk(out, c->edition, path, 1, offset, uid, gid, c->packing,
                     c->arch, 0, &geom, 1, &err, slice, label, 0, NULL);
}

int filsys_open_arch(filsys_t **out, int edition, const char *path, int readonly,
                     uint64_t offset, uid_t uid, gid_t gid, const char *packing,
                     const char *arch, int force, const filsys_geom_t *geom,
                     int no_lock, const char **errmsg) {
    return filsys_open_disk(out, edition, path, readonly, offset, uid, gid,
                            packing, arch, force, geom, no_lock, errmsg, FILSYS_SLICE_NONE, NULL);
}

int filsys_open(filsys_t **out, int edition, const char *path, int readonly,
                uint64_t offset, uid_t uid, gid_t gid, const char *packing) {
    return filsys_open_arch(out, edition, path, readonly, offset, uid, gid, packing, NULL, 0, NULL, 0, NULL);
}

/* Whether an edition of the free-list family writes inodes of type `t`. */
static int type_written(const filsys_desc_t *d, int ver, uint32_t t) {
    if (t == d->ifdir || t == d->ifreg || t == d->ifchr || t == d->ifblk)
        return 1;
    if (d->ifmpc && (t == d->ifmpc || t == d->ifmpb))
        return ver != FILSYS_SYSIII;   /* System III dropped the multiplexed files */
    return (d->ififo && t == d->ififo) || (d->iflnk && t == d->iflnk) ||
           (d->ifsock && t == d->ifsock);
}

int filsys_faults(filsys_t *k, uint64_t *impossible, uint64_t *faults) {
    filsys_edition_t *fs = k->fs;
    *impossible = *faults = 0;
    if (fs->desc.nocheck)
        return -ENOTSUP;
    fs->quiet = 1;
    if (k->ver != FILSYS_V1 && k->ver != FILSYS_PDP7 && fs->desc.ifmt) {
        uint32_t max = fs->desc.ops->maxino(fs);
        for (uint32_t ino = 1; ino <= max; ino++) {
            filsys_inode_t ip;
            if (k->inode->read_inode(fs, ino, &ip) == 0 && ip.mode &&
                !type_written(&fs->desc, k->ver, ip.mode & fs->desc.ifmt))
                ++*impossible;
        }
    }
    filsys_check_t rep;
    memset(&rep, 0, sizeof rep);
    int rc = filsys_check_common(&fs->desc, fs, &rep,
                              FILSYS_CK_FORCE | FILSYS_CK_QUIET | FILSYS_CK_SILENT);
    /* any one fault outweighs what the superblock says of itself; there, a
     * value it could not hold outweighs totals that merely do not match */
    *faults = 64 * ((uint64_t)rep.errors + rep.missing_blocks + rep.dup_blocks) +
              4 * rep.doubt + 2 - rep.agree;
    fs->quiet = 0;
    return rc == -ENOMEM || rc == -EFBIG ? rc : 0;
}

unsigned filsys_systems(filsys_t *k) {
    if (k->ver != FILSYS_UFS1 && k->ver != FILSYS_UFS2)
        return 0;
    return ffs_survey(k->fs);
}

const char *filsys_note(const filsys_t *k) {
    if (k->ver != FILSYS_UFS1 && k->ver != FILSYS_UFS2)
        return NULL;
    return ffs_note_of(k->fs);
}

int filsys_marks(filsys_t *k, char *buf, size_t n) {
    if (k->ver != FILSYS_UFS1 && k->ver != FILSYS_UFS2)
        return -EINVAL;
    ffs_examine(k->fs);
    return ffs_marks_text(k->fs, buf, n) ? -ENOENT : 0;
}

int filsys_choose_system(filsys_t *fs, const char *name) {
    if (fs->ver != FILSYS_UFS1 && fs->ver != FILSYS_UFS2)
        return -EINVAL;
    return ffs_choose_system(fs->fs, name);
}

int filsys_close(filsys_t *fs) {
    if (!fs)
        return 0;
    /* Error contract: filsys_close must never return 0 if any step failed.  The
     * final flush's error wins over a mark_clean error, because a failed flush
     * can leave the whole image inconsistent whereas a failed mark_clean is a
     * recoverable flag. */
    int rc = 0;
    if (fs->fs) {
        /* A clean unmount clears s_fmod (the image is now consistent).  This
         * happens on the mount path, not in the backend close: fsck opens the
         * same backend read-write to repair, and a partial repair must not
         * clear s_fmod (a clean flag would make the next check skip it). */
        if (!fs->readonly && fs->ops->mark_clean) {
            int r = fs->ops->mark_clean(fs->fs);
            if (r && !rc)
                rc = r;
        }
        int r = fs->ops->close(fs->fs);
        if (r)
            rc = r;                     /* flush failure dominates */
    }
    filsys_fl_free(fs->fs);
    filsys_free(FILSYS_AL_MOUNT, fs->fs, fs->fs->desc.state_size);
    filsys_free(FILSYS_AL_MOUNT, fs, sizeof(*fs));
    return rc;
}

/* Test hook: swap the byte-slice transport (fault injection).  Internal, used
 * by the fault-injection regression test to drive block I/O failures. */
void filsys_set_io(filsys_t *fs, const filsys_io_t *io) {
    fs->fs->io = io;
}

int filsys_sync(filsys_t *fs) {
    int rc = fs->ops->sync(fs->fs);
    /* ops->sync pushed the superblock and pending metadata into the host page
     * cache via pwrite.  fsync the backing fd so the FUSE fsync path -- and an
     * application's fsync(2) on a mounted file -- actually reaches the device
     * rather than stopping at the cache: without this the guarantee ends at
     * "process-crash durable" and says nothing about host crash / power loss. */
    if (rc == 0 && !fs->readonly && fs->fs->fd >= 0)
        rc = filsys_host_fsync(fs->fs->fd);
    return rc;
}

int filsys_is_readonly(const filsys_t *fs) {
    return fs->readonly;
}

int filsys_edition(const filsys_t *fs) {
    return fs->ver;
}

void filsys_set_disk_owners(filsys_t *fs, int on) {
    fs->disk_owners = on != 0;
}

int filsys_choose_codec(filsys_t *fs, const char *name) {
    if (!fs->fs->desc.word)
        return -EINVAL;
    const p7_data_codec_t *c = filsys_data_codec_by_name(name);
    if (!c)
        return -EINVAL;
    fs->fs->data_codec = c;
    fs->fs->desc.bsize = filsys_data_codec_bytes(c);
    return 0;
}

static void report_nothing(void *arg, const char *text) {
    (void)arg;
    (void)text;
}

void filsys_set_report(filsys_t *fs, filsys_report_t fn, void *arg) {
    fs->fs->report = fn ? fn : report_nothing;
    fs->fs->report_arg = arg;
}

uid_t filsys_uid(const filsys_t *fs) {
    return fs->uid;
}

gid_t filsys_gid(const filsys_t *fs) {
    return fs->gid;
}

int filsys_check(filsys_t *fs) {
    return fs->ops->check(fs->fs);
}

int filsys_invariants(filsys_t *fs, filsys_check_t *rep) {
    /* Every backend state is a filsys_edition_t (v1fs_t and p7fs_t alias it),
     * so passing the state as its own format descriptor is correct here -- the
     * same `fs, fs` pairing filsys_check_op uses.  FORCE bypasses the
     * is_clean short-circuit; QUIET drops the always-on chatter. */
    return filsys_check_common(&fs->fs->desc, fs->fs, rep, FILSYS_CK_FORCE | FILSYS_CK_QUIET);
}

int filsys_walk(filsys_t *fs, uint32_t ino, const char *name, uint32_t *out) {
    if (strlen(name) > fs->fs->desc.max_namlen)
        return -ENAMETOOLONG;
    filsys_inode_t dip;
    int rc = read_inode(fs, ino, &dip);
    if (rc) return rc;
    if (!mode_is_dir(fs->fs, &dip))
        return -ENOTDIR;
    return dir_lookup(fs, &dip, name, out);
}

int filsys_read_inode(filsys_t *fs, uint32_t ino, filsys_inode_t *ip) {
    return read_inode(fs, ino, ip);
}

uint32_t filsys_rootino(const filsys_t *fs) {
    return fs->fs->desc.rootino;
}

uint32_t filsys_namemax(const filsys_t *fs) {
    return fs->fs->desc.max_namlen;
}

int filsys_is_dir(const filsys_t *fs, const filsys_inode_t *ip) {
    return mode_is_dir(fs->fs, ip);
}

int filsys_stat_inode(filsys_t *fs, const filsys_inode_t *ip, filsys_stat_t *st) {
    memset(st, 0, sizeof(*st));
    st->ino   = ip->ino;
    st->mode  = (uint32_t)mode_to_posix(fs->fs, ip);
    st->nlink = (uint32_t)ip->nlink;
    st->uid   = fs->disk_owners ? ip->uid : (uint32_t)fs->uid;
    st->gid   = fs->disk_owners ? ip->gid : (uint32_t)fs->gid;
    st->size  = ip->size;
    st->flags = ip->flags;
    if (mode_is_device(fs->fs, ip)) {
        /* V7 packs 8-bit major + 8-bit minor into one word; a later format
         * says for itself. */
        st->rdev = ip->addr[0];
        if (fs->ops->devnum) {
            fs->ops->devnum(fs->fs, ip->addr[0], &st->rdev_major, &st->rdev_minor);
        } else {
            st->rdev_major = (uint32_t)(st->rdev >> 8) & 0xff;
            st->rdev_minor = (uint32_t)st->rdev & 0xff;
        }
    }
    st->atime = ip->atime;
    st->mtime = ip->mtime;
    st->ctime = ip->ctime;
    st->birthtime = ip->birthtime;
    st->atime_nsec = ip->atime_nsec;
    st->mtime_nsec = ip->mtime_nsec;
    st->ctime_nsec = ip->ctime_nsec;
    st->birthtime_nsec = ip->birthtime_nsec;
    uint32_t blksize = fs->ops->blocksize(&fs->fs->desc);
    st->blksize = blksize;
    /* Only blocks actually allocated are counted -- a hole (zero block address)
     * is not, so a sparse file reports fewer bytes than size implies.  An
     * unreadable indirect block makes the total unknowable; report the error
     * rather than a guessed (zero) count. */
    uint64_t blocks = 0;
    int rc = fs->inode->allocated_blocks(fs->fs, ip, &blocks);
    if (rc)
        return rc;
    st->bytes = blocks * (fs->fs->desc.stat_unit ? fs->fs->desc.stat_unit : blksize);
    return 0;
}

int filsys_dir_seek(filsys_t *fs, uint32_t ino, uint64_t off, filsys_iter_t *it) {
    filsys_inode_t ip;
    int rc = read_inode(fs, ino, &ip);
    if (rc) return rc;
    if (!mode_is_dir(fs->fs, &ip)) return -ENOTDIR;
    /* A corrupt di_size must not turn the scan into a multi-gigabyte walk. */
    if (ip.size > maxfile(fs)) return -EFBIG;
    size_t bufsz = filsys_bufsize(fs->fs);
    filsys_iter_state_t *st = filsys_alloc(FILSYS_AL_SCRATCH, sizeof(*st) + bufsz, 0);
    if (!st) return -ENOMEM;
    st->bufsz = bufsz;
    st->fs = fs->fs;
    st->ip = ip;
    st->buf = (uint8_t *)(st + 1);
    st->buf_n = 0;
    st->buf_off = 0;
    st->next_off = off;
    it->state = st;
    return 0;
}

int filsys_dir_next(filsys_iter_t *it, uint32_t *ino, const char **name,
                    uint16_t *namlen, uint64_t *next_off) {
    filsys_iter_state_t *st = it->state;
    return st->fs->desc.ops->dir->dir_iter(st, ino, name, namlen, next_off);
}

int filsys_dir_release(filsys_iter_t *it) {
    filsys_iter_state_t *st = it->state;
    if (st)
        filsys_free(FILSYS_AL_SCRATCH, st, sizeof(*st) + st->bufsz);
    it->state = NULL;
    return 0;
}

/* Is directory `ino` empty (holding only "." and "..")?  1 empty, 0 not,
 * or -errno.  Used by rmdir and the rename target check. */
static int dir_is_empty(filsys_t *fs, uint32_t ino) {
    filsys_iter_t it;
    int rc = filsys_dir_seek(fs, ino, 0, &it);
    if (rc) return rc;
    uint32_t eino;
    const char *name;
    uint16_t namlen;
    uint64_t next;
    while ((rc = filsys_dir_next(&it, &eino, &name, &namlen, &next)) == 1) {
        int dot = (namlen == 1 && name[0] == '.');
        int dotdot = (namlen == 2 && name[0] == '.' && name[1] == '.');
        if (!dot && !dotdot) {
            filsys_dir_release(&it);
            return 0;
        }
    }
    filsys_dir_release(&it);
    return rc < 0 ? rc : 1;
}

ssize_t filsys_read_ino(filsys_t *fs, uint32_t ino, void *buf, size_t size, off_t off) {
    filsys_inode_t ip;
    int rc = read_inode(fs, ino, &ip);
    if (rc) return rc;
    return file_read(fs, &ip, (uint8_t *)buf, size, off);
}

int filsys_next_data(filsys_t *fs, uint32_t ino, off_t off, off_t *next) {
    *next = off;
    filsys_inode_t ip;
    int rc = read_inode(fs, ino, &ip);
    if (rc) return rc;
    if (off < 0 || mode_is_device(fs->fs, &ip))
        return -EINVAL;
    *next = (off_t)ip.size;
    if ((uint64_t)off >= ip.size)
        return 0;
    /* a short symlink kept in the inode is all data */
    ssize_t done = 0;
    if (fs->inode->inline_read &&
        fs->inode->inline_read(fs->fs, &ip, (uint8_t *)&done, 0, off, &done)) {
        *next = off;
        return done < 0 ? (int)done : 0;
    }
    uint32_t bsize = fs->ops->blocksize(&fs->fs->desc);
    filsys_bno_t at = 0;
    rc = filsys_seek_data(fs->fs, &ip, filsys_div((uint64_t)off, bsize),
                          filsys_div(ip.size - 1, bsize) + 1, &at);
    if (rc == 0 || rc == -ENOMEM)
        return rc;
    uint64_t pos = (uint64_t)at * bsize;
    if (pos < (uint64_t)off)
        pos = (uint64_t)off;
    if (pos < ip.size)
        *next = (off_t)pos;
    return rc < 0 ? rc : 0;
}

ssize_t filsys_write_ino(filsys_t *fs, uint32_t ino, const void *buf, size_t size, off_t off) {
    filsys_inode_t ip;
    int rc = read_inode(fs, ino, &ip);
    if (rc) return rc;
    if (off < 0)
        return -EINVAL;
    /* A directory's contents belong to the directory calls; bytes written into
     * it would be read back as entries naming arbitrary inodes. */
    if (mode_is_dir(fs->fs, &ip))
        return -EISDIR;
    if (fs->fs->data_codec &&
        filsys_data_codec_takes(fs->fs->data_codec, buf, size, (uint64_t)off))
        return -EINVAL;
    if ((ip.flags & FILSYS_FL_IMMUTABLE) ||
        ((ip.flags & FILSYS_FL_APPEND) && (uint64_t)off != ip.size))
        return -EPERM;
    /* A write past the per-format file-size ceiling can never succeed; reject
     * it before the first block is allocated so there is nothing to unwind.
     * Compared without the sum, which a size near SIZE_MAX wraps on a 64-bit
     * host (off + size past 2^64 came out small and passed). */
    uint64_t lim = maxfile(fs);
    if ((uint64_t)size > lim || (uint64_t)off > lim - (uint64_t)size)
        return -EFBIG;

    uint64_t oldsize = ip.size;
    ssize_t n = file_write(fs, &ip, (const uint8_t *)buf, size, off);
    if (n < 0) {
        /* rollback: a legal-sized write can still fail partway (ENOSPC, EIO) --
         * collect the blocks it allocated past the original size, reset the
         * inode, then free the collected blocks.  The reset is persisted before
         * the free, so a failed write leaves leaks (B, recoverable) rather than
         * aliasing (D). */
        uint32_t bsize = fs->ops->blocksize(&fs->fs->desc);
        filsys_bno_t first_blk = oldsize ? filsys_div(oldsize - 1, bsize) + 1 : 0;
        filsys_blklist_t *bl = NULL;
        rc = itrunc_from(fs, &ip, first_blk, &bl);
        if (rc == 0)
            rc = write_inode(fs, ino, &ip);
        /* A rollback failure is more severe than the write error it was
         * cleaning up: the inode would now hold dangling block pointers. */
        if (rc) {
            filsys_blklist_discard(bl);
            return rc;
        }
        filsys_blklist_release(bl);   /* shrunk inode persisted: drop ownership */
        rc = filsys_blklist_drain(fs->fs, bl);
        if (rc)
            return rc;
    }
    if (n > 0) {
        rc = touch(fs, ino, 1);
        if (rc)
            return rc;
    }
    return n;
}

/* ---- mutation primitives --------------------------------------------------
 *
 * Named folds behind the mutation ops below.  Each gives one ordering rule or
 * decision a single definition rather than a per-op copy:
 *
 *   inode_create   -- ialloc + initialise + persist a fresh inode
 *   inode_destroy  -- truncate + clear + free an inode (defined above)
 *   remove_name    -- dir_remove + link-count decrement + orphan/defer decision */

/* Preflight for every namespace-creating op (create, mkdir, mknod, symlink).
 * Resolves the parent, then applies the two checks each op used to be missing:
 * the parent must be a directory (otherwise a dirent gets written into the
 * middle of a regular file), and the final name must be free (otherwise two
 * entries with the same name end up pointing at different inodes, which no
 * later fsck pass reports).  Read-only: nothing here writes, so a failure
 * leaves the image untouched.  Lookup errors other than -ENOENT are preserved
 * -- an -EIO reading the parent must not be mistaken for "the name is free". */
/* chflags, as the BSDs' ufs_vnops.c keeps it.  A flagged file is not changed,
 * cut, linked, renamed or removed (but an append-only one is added to at its
 * end); an immutable directory gains and loses no entry, an append-only one
 * loses none. */
static int flagged(const filsys_inode_t *ip) {
    return (ip->flags & (FILSYS_FL_IMMUTABLE | FILSYS_FL_APPEND)) != 0;
}

static int preflight_create(filsys_t *fs, filsys_inode_t *ddir, const char *name) {
    if (!mode_is_dir(fs->fs, ddir))
        return -ENOTDIR;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
        return -EEXIST;
    uint32_t present;
    int rc = dir_lookup(fs, ddir, name, &present);
    if (rc == 0)
        return -EEXIST;
    if (rc != -ENOENT)
        return rc;
    return ddir->flags & FILSYS_FL_IMMUTABLE ? -EPERM : 0;
}

/* Undo a name that a *failed* dir_add may nonetheless have left on disk.
 *
 * dir_add commits the directory's data blocks before the parent inode, so a
 * failure at the inode write can still have made the name visible -- most
 * plainly when the record reused a slot freed earlier, where no size change was
 * needed.  Callers used to read a non-zero return as "the name never landed"
 * and free the new inode, leaving a directory entry on a free inode that the
 * next ialloc hands to an unrelated file (class D aliasing).
 *
 * So don't infer: re-read the parent from disk and look.  Returns 0 if the name
 * is now definitely absent and the inode is safe to destroy, or -errno if it
 * may still be reachable -- in which case the caller leaves the inode live, and
 * the leftover is a file under a name the caller did not want (class C) rather
 * than two names sharing one inode. */
static int withdraw_name(filsys_t *fs, uint32_t dino, const char *name, uint32_t nino) {
    filsys_inode_t fresh;
    int rc = read_inode(fs, dino, &fresh);
    if (rc) return rc;
    uint32_t found;
    rc = dir_lookup(fs, &fresh, name, &found);
    if (rc == -ENOENT)
        return 0;               /* the name never landed */
    if (rc)
        return rc;              /* can't tell: assume it did */
    if (found != nino)
        return 0;               /* not the entry we made */
    return dir_remove(fs, &fresh, name);
}

/* Allocate a fresh inode of `type`, initialise its mode/ownership/timestamps,
 * and persist it.  nlink is 2 for a directory (its own "." plus the parent
 * entry), 1 otherwise; a device carries its packed (major<<8)|minor number in
 * addr[0] -- a non-block address that inode_destroy's truncate leaves alone.
 * On success `ino`/`ip` hold the number and the written state; the caller links
 * it into the namespace and, if that fails, tears it down with inode_destroy. */
static int inode_create(filsys_t *fs, mode_t mode, uid_t uid, gid_t gid,
                        int type, uint64_t rdev, uint32_t *ino, filsys_inode_t *ip) {
    int rc = ialloc(fs, ino);
    if (rc) return rc;
    memset(ip, 0, sizeof *ip);
    ip->ino = *ino;
    ip->mode = mode_to_disk(fs->fs, mode, type);
    ip->nlink = (type == FILSYS_FT_DIR) ? 2 : 1;
    ip->uid = (uint32_t)uid;
    ip->gid = (uint32_t)gid;
    changed_now(fs, ip);
    ip->atime = ip->mtime = ip->birthtime = ip->ctime;
    ip->atime_nsec = ip->mtime_nsec = ip->birthtime_nsec = ip->ctime_nsec;
    if (rdev)
        ip->addr[0] = rdev;
    rc = write_inode(fs, *ino, ip);
    if (rc) {
        ifree(fs, *ino);
        return rc;
    }
    return 0;
}

/* Remove `name` from parent `ddir` and decrement the named inode's link count.
 * Reports in *d whether the inode is now orphaned and whether the caller asked
 * to defer its free (`defer`): a deferred orphan is left on disk (mode
 * preserved) for a later filsys_free_ino.  The caller persists the link count
 * and then either destroys (inode_destroy) or leaves it orphaned. */
typedef struct {
    int orphaned;   /* nlink dropped to 0: no names remain */
    int deferred;   /* orphaned and the caller asked to defer the free */
} rm_desc_t;

static int remove_name(filsys_t *fs, filsys_inode_t *ddir, const char *name,
                       uint32_t ino, filsys_inode_t *ip, int defer, rm_desc_t *d) {
    int rc = dir_remove(fs, ddir, name);
    if (rc) return rc;
    ip->nlink--;
    filsys_instr_link(ino, ip->nlink + 1, ip->nlink);
    d->orphaned = ip->nlink <= 0;
    d->deferred = d->orphaned && defer;
    return 0;
}

/* ---- mutation ops and the rollback policy --------------------------------
 *
 * Every function below that changes on-disk state splits into a read-only
 * preflight (read_inode, dir_lookup, ancestor/type/emptiness checks) and a mutation
 * sequence (ialloc, write_inode, dir_add, dir_remove).  Each mutation op marks
 * the boundary with the one-line marker "validation/mutation line": nothing
 * above that line writes, so nothing above it can fail partway through a
 * mutation.
 *
 * Below the line, a multi-step operation that fails partway must undo the steps
 * already taken.  This file has no journal, so every undo is a plain
 * compensating call, best-effort.  The rollback rule, applied at every such
 * call site (each tagged with a `rollback:` comment, so `grep rollback:` lists
 * them all):
 *
 *   * check the undo's result and return it on failure; or
 *   * if the failure is unrepresentable -- no recovery cheaper than the state
 *     it would leave -- say so and name the failure class the leftover falls
 *     into: A clean, B leak (orphaned inode / missing block), C inconsistency
 *     (link count), or D aliasing.
 *
 * The invariant this file defends: a rollback must never turn a recoverable
 * failure into class D (a block or inode claimed twice).  When an undo cannot
 * be made safe, leave a leak (B) or an inconsistency (C) -- fsck repairs both
 * -- rather than free state that is still reachable. */

int filsys_create_in(filsys_t *fs, uint32_t dir, const char *name, mode_t mode,
                     uid_t uid, gid_t gid, uint32_t *ino) {
    int rc = uidgid_fit(fs, uid, gid);
    if (rc) return rc;
    filsys_inode_t ddir;
    rc = read_inode(fs, dir, &ddir);
    if (rc) return rc;
    rc = preflight_create(fs, &ddir, name);
    if (rc) return rc;
    /* ---- validation/mutation line: no persistent write above ---- */
    uint32_t nino;
    filsys_inode_t nip;
    rc = inode_create(fs, mode, uid, gid, FILSYS_FT_REG, 0, &nino, &nip);
    if (rc) return rc;
    int arc = dir_add(fs, &ddir, nino, name);
    if (arc) {
        /* rollback: confirm the name is gone before tearing the inode down.
         * inode_destroy frees it only once the clear has persisted; a failed
         * teardown leaves it allocated -- a recoverable leak (B), not live state
         * returned to the allocator (D).  If the name cannot be withdrawn, keep
         * the inode: a reachable file (C) beats a dangling entry (D). */
        if (withdraw_name(fs, dir, name, nino) == 0)
            (void)inode_destroy(fs, nino, &nip);
        return arc;
    }
    if (ino)
        *ino = nino;
    return touch(fs, dir, 1);
}

int filsys_mkdir_in(filsys_t *fs, uint32_t dir, const char *name, mode_t mode,
                    uid_t uid, gid_t gid) {
    int rc = uidgid_fit(fs, uid, gid);
    if (rc) return rc;
    filsys_inode_t ddir;
    rc = read_inode(fs, dir, &ddir);
    if (rc) return rc;
    rc = preflight_create(fs, &ddir, name);
    if (rc) return rc;
    if (links_full(fs, &ddir))
        return -EMLINK;
    /* ---- validation/mutation line: no persistent write above ---- */
    uint32_t nino;
    filsys_inode_t nip;
    rc = inode_create(fs, mode, uid, gid, FILSYS_FT_DIR, 0, &nino, &nip);
    if (rc) return rc;
    rc = dir_add(fs, &nip, nino, ".");
    if (rc) goto fail;
    /* The parent's count goes up before the new ".." that it counts is
     * written, so a crash leaves it one high (fsck repairs), never short. */
    ddir.nlink++;
    rc = write_inode(fs, dir, &ddir);
    if (rc) {
        ddir.nlink--;   /* in core only: the bump did not persist */
        goto fail;
    }
    rc = dir_add(fs, &nip, dir, "..");
    if (rc) goto unbump;
    rc = dir_add(fs, &ddir, nino, name);
    if (rc) {
        /* The entry may have landed even though dir_add failed; withdraw it
         * before `fail` frees the inode (see withdraw_name).  If it cannot be
         * withdrawn, the new directory stays live under that name (C). */
        if (withdraw_name(fs, dir, name, nino) != 0)
            return rc;
        /* withdraw_name rewrote the parent from a fresh read; take it up again
         * so the count we lower below is the one on disk */
        if (read_inode(fs, dir, &ddir) != 0)
            goto fail;   /* the parent stays one high (C) */
        goto unbump;
    }
    return touch(fs, dir, 1);
unbump:
    /* rollback: the new ".." (and name) are not in place, so lower the
     * parent's count again; failing, it stays one high (C) */
    ddir.nlink--;
    (void)write_inode(fs, dir, &ddir);
fail:
    /* rollback: the parent entry never landed (or its update failed).  Free the
     * new directory's "." and ".." blocks, then its inode, so it isn't orphaned.
     * Only free the inode once the cleared state has persisted; otherwise leave
     * it allocated -- a recoverable leak (B), not live state returned to the
     * free list. */
    {
        filsys_blklist_t *bl = NULL;
        /* rollback (best-effort): free the freshly-made dir's "." and ".."
         * blocks.  Unchecked: if the free fails, the blocks leak (B) rather than
         * alias -- the cleared inode simply leaves them unreferenced. */
        itrunc(fs, &nip, &bl);
        nip.mode = 0;
        if (write_inode(fs, nino, &nip) == 0) {
            filsys_blklist_release(bl);   /* cleared inode persisted: drop ownership */
            (void)filsys_blklist_drain(fs->fs, bl);   /* rc is already an error */
            ifree(fs, nino);
        } else {
            filsys_blklist_discard(bl);
        }
    }
    return rc;
}

int filsys_devword(filsys_t *fs, uint32_t major, uint32_t minor,
                   uint64_t *rdev) {
    if (fs->ops->devword)
        return fs->ops->devword(fs->fs, major, minor, rdev);
    if (major > 0xff || minor > 0xff)
        return -EINVAL;
    *rdev = major << 8 | minor;
    return 0;
}

int filsys_mknod_in(filsys_t *fs, uint32_t dir, const char *name, mode_t mode,
                    uint64_t rdev, uid_t uid, gid_t gid) {
    if (uidgid_fit(fs, uid, gid))
        return -EINVAL;
    /* A FIFO is made only where the edition has a type for it (IFIFO 010000:
     * System III and V, Xenix, Coherent's IFPIPE); V7 and the BSDs have none,
     * and a bogus char device would be worse than EPERM.  A regular file is
     * accepted: OpenBSD's VFS routes O_CREAT through mknod(2) rather than a
     * separate create callback, and Linux never does, so this is one behaviour
     * for both platforms. */
    int ischr = (mode & S_IFMT) == S_IFCHR;
    int isblk = (mode & S_IFMT) == S_IFBLK;
    int isreg = (mode & S_IFMT) == S_IFREG;
    int isfifo = (mode & S_IFMT) == S_IFIFO && fs->fs->desc.ififo;
    if (!ischr && !isblk && !isreg && !isfifo)
        return -EPERM;
    if (isreg)
        return filsys_create_in(fs, dir, name, mode & 07777, uid, gid, NULL);
    /* V1 has no device type bits: devices are the fixed inodes 1..40, wired up
     * by the kernel at boot (u0.s), not created with mknod(2). */
    if (fs->ver == FILSYS_V1)
        return -EPERM;
    filsys_inode_t ddir;
    int rc = read_inode(fs, dir, &ddir);
    if (rc) return rc;
    rc = preflight_create(fs, &ddir, name);
    if (rc) return rc;
    /* ---- validation/mutation line: no persistent write above ---- */
    uint32_t nino;
    filsys_inode_t nip;
    rc = inode_create(fs, mode, uid, gid,
                      isfifo ? FILSYS_FT_FIFO : isblk ? FILSYS_FT_BLK : FILSYS_FT_CHR,
                      isfifo ? 0 : rdev, &nino, &nip);
    if (rc) return rc;
    rc = dir_add(fs, &ddir, nino, name);
    if (rc) {
        /* rollback: withdraw the name first, then tear the inode down (see
         * filsys_create).  A failed teardown leaves a recoverable leak (B),
         * never state returned live to the free list (D). */
        if (withdraw_name(fs, dir, name, nino) == 0)
            (void)inode_destroy(fs, nino, &nip);
        return rc;
    }
    return touch(fs, dir, 1);
}

/* Drop one name.  The public unlink refuses a directory (rmdir keeps ".." and
 * the link counts right); rename, which fixes those itself, drops a moved
 * directory's old name through here with dirs_ok set. */
/* The parent a directory's ".." names, or 0 if it cannot be read.  A directory
 * may have several names (V7 lets the superuser link one, and filsys keeps
 * that), but ".." names only one parent, and only that parent's link count
 * holds the reference; rename and rmdir adjust that parent, not whichever
 * parent the name being moved or removed happens to be in. */
static uint32_t dotdot_of(filsys_t *fs, uint32_t dino) {
    filsys_inode_t dip;
    uint32_t p;
    if (read_inode(fs, dino, &dip) || dir_lookup(fs, &dip, "..", &p))
        return 0;
    return p;
}

static int unlink_name(filsys_t *fs, uint32_t dir, const char *name, int defer,
                       int dirs_ok) {
    filsys_inode_t ddir;
    int rc = read_inode(fs, dir, &ddir);
    if (rc) return rc;
    uint32_t ino;
    rc = dir_lookup(fs, &ddir, name, &ino);
    if (rc) return rc;
    filsys_inode_t ip;
    if (read_inode(fs, ino, &ip)) return -EIO;
    if (!dirs_ok && mode_is_dir(fs->fs, &ip))
        return -EISDIR;
    if (flagged(&ddir) || flagged(&ip))
        return -EPERM;
    /* ---- validation/mutation line: no persistent write above ---- */
    rm_desc_t d;
    rc = remove_name(fs, &ddir, name, ino, &ip, defer, &d);
    if (rc) return rc;
    if (d.orphaned && !d.deferred)
        return inode_destroy(fs, ino, &ip);   /* last name gone, not open */
    /* Still linked, or deferred (hard_remove): persist the decremented link
     * count and leave the orphaned inode for a later filsys_free_ino. */
    changed_now(fs, &ip);
    return write_inode(fs, ino, &ip);
}

int filsys_unlink_in(filsys_t *fs, uint32_t dir, const char *name, int defer) {
    int rc = unlink_name(fs, dir, name, defer, 0);
    return rc ? rc : touch(fs, dir, 1);
}

static int rmdir_with(filsys_t *fs, uint32_t dir, const char *name,
                      filsys_inode_t *ddir, filsys_inode_t *tip,
                      filsys_inode_t *uip) {
    /* rmdir("d/.") would free d while its parent still names it (POSIX: EINVAL);
     * rmdir("d/..") would remove d's parent from under it. */
    if (!strcmp(name, "."))
        return -EINVAL;
    if (!strcmp(name, ".."))
        return -ENOTEMPTY;
    int rc = read_inode(fs, dir, ddir);
    if (rc) return rc;
    uint32_t ino;
    rc = dir_lookup(fs, ddir, name, &ino);
    if (rc) return rc;
    if (read_inode(fs, ino, tip)) return -EIO;
    if (!mode_is_dir(fs->fs, tip)) return -ENOTDIR;
    if (flagged(ddir) || flagged(tip))
        return -EPERM;
    int e = dir_is_empty(fs, ino);
    if (e < 0) return e;
    if (!e) return -ENOTEMPTY;
    /* ---- validation/mutation line: no persistent write above ---- */
    /* One fewer name points at the directory now.  Its nlink counts its own "."
     * plus each parent entry (a historical directory may be hard-linked); it is
     * orphaned -- and freed -- only when "." alone remains (nlink <= 1). */
    tip->nlink--;
    if (tip->nlink > 1) {
        /* Still linked elsewhere: drop just this name and persist the child's
         * decremented link count.  The parent's nlink is unchanged -- the
         * child's ".." entry survives. */
        rc = dir_remove(fs, ddir, name);
        if (rc) return rc;
        return write_inode(fs, ino, tip);
    }
    /* Orphaned: the name goes first, then the directory, whose ".." counted
     * its parent; that parent's count drops last, so that a crash anywhere
     * leaves it one high (fsck repairs), never short.  The parent is the one
     * ".." names, which for a directory that was linked elsewhere need not be
     * the directory its last name was in. */
    uint32_t up = dotdot_of(fs, ino);
    if (up == 0) up = dir;
    rc = dir_remove(fs, ddir, name);
    if (rc) return rc;
    rc = inode_destroy(fs, ino, tip);   /* orphaned: truncate, clear, free */
    if (rc) return rc;
    if (read_inode(fs, up, uip) == 0 && uip->nlink > 1) {
        uip->nlink--;
        rc = write_inode(fs, up, uip);
    }
    return rc;
}

int filsys_rmdir_in(filsys_t *fs, uint32_t dir, const char *name) {
    filsys_inode_t *ip = filsys_alloc(FILSYS_AL_SCRATCH, 3 * sizeof *ip, 1);
    if (!ip)
        return -ENOMEM;
    int rc = rmdir_with(fs, dir, name, &ip[0], &ip[1], &ip[2]);
    filsys_free(FILSYS_AL_SCRATCH, ip, 3 * sizeof *ip);
    if (!rc)
        rc = touch(fs, dir, 1);
    return rc;
}

/* Is `anc_ino` an ancestor of directory `dir_ino` (does dir_ino sit in
 * anc_ino's subtree)?  Walk ".." from dir_ino up to the root.  A directory
 * linked or renamed into its own subtree would make a cycle that lookup and
 * fsck would then chase forever, so both operations refuse it.
 *
 * Returns 1 if anc_ino is an ancestor, 0 if dir_ino provably reaches the root
 * without meeting it, or a negative errno when the walk cannot be completed.
 * Callers must fail closed: a negative result is not "safe", it is "unknown". */
static int dir_ancestor(filsys_t *fs, uint32_t anc_ino, uint32_t dir_ino) {
    uint32_t cur = dir_ino, guard = 0;
    while (cur != (uint32_t)fs->fs->desc.rootino && cur != 0 && guard++ < 65536) {
        if (cur == anc_ino)
            return 1;
        filsys_inode_t ip;
        uint32_t next;
        int rc = read_inode(fs, cur, &ip);
        if (rc)
            return rc;
        rc = dir_lookup(fs, &ip, "..", &next);
        if (rc)
            return rc;
        cur = next;
    }
    if (guard >= 65536)
        return -ELOOP;   /* parent chain loops: cannot establish safety */
    return 0;
}

/* The new name and the link count it adds: rename's first half, too, which is
 * why it leaves the directory's times to its caller.  A caller told of an error
 * here undoes nothing that was done. */
static int link_name(filsys_t *fs, uint32_t src_ino, uint32_t dir, const char *name) {
    filsys_inode_t ddir;
    int rc = read_inode(fs, dir, &ddir);
    if (rc) return rc;
    /* the parent is a directory and the name is free: a second entry of the
     * same name would hide behind the first */
    rc = preflight_create(fs, &ddir, name);
    if (rc) return rc;
    filsys_inode_t ip;
    if (read_inode(fs, src_ino, &ip)) return -EIO;
    if (flagged(&ip))
        return -EPERM;
    /* A directory may be hard-linked (V7 lets the superuser do it), but never
     * into its own subtree -- that would form a cycle. */
    if (mode_is_dir(fs->fs, &ip)) {
        int a = dir_ancestor(fs, src_ino, dir);
        if (a == 1) return -EINVAL;   /* would form a cycle */
        if (a < 0) return a;          /* cannot verify: fail closed */
    }
    if (links_full(fs, &ip))
        return -EMLINK;
    /* ---- validation/mutation line: no persistent write above ---- */
    /* The count goes up before the entry it counts is written, as V7's link()
     * does (iupdat before wdir).  A crash between the two leaves the count one
     * high, a leak fsck repairs; the other order left two names on a count of
     * one, and unlinking either freed an inode the other still named. */
    ip.nlink++;
    changed_now(fs, &ip);
    filsys_instr_link(src_ino, ip.nlink - 1, ip.nlink);
    rc = write_inode(fs, src_ino, &ip);
    if (rc)
        return rc;
    rc = dir_add(fs, &ddir, src_ino, name);
    if (rc) {
        /* rollback: lower the count again, but only once the name is known
         * not to have landed; otherwise the count stays high (C), never short. */
        if (withdraw_name(fs, dir, name, src_ino) == 0) {
            ip.nlink--;
            filsys_instr_link(src_ino, ip.nlink + 1, ip.nlink);
            (void)write_inode(fs, src_ino, &ip);   /* failing: one high (C) */
        }
    }
    return rc;
}

int filsys_link_in(filsys_t *fs, uint32_t src_ino, uint32_t dir, const char *name) {
    int rc = link_name(fs, src_ino, dir, name);
    return rc ? rc : touch(fs, dir, 1);
}

/* rename(2) flags (the Linux renameat2 ABI; frozen values).  FUSE3 passes them
 * on Linux; FUSE2 (OpenBSD) passes none.  filsys supports only NOREPLACE --
 * the kernel's silly-rename for unlink-of-open-file uses it, so the descriptor
 * (now ino-keyed) can outlive the directory entry. */
enum { FS_RENAME_NOREPLACE = 1 };

/* rename_with's inodes, too many for a stack */
struct rename_inodes {
    filsys_inode_t sdirip, sip, tdirip, other, tip;
};

static int rename_on(filsys_t *fs, uint32_t sdir, const char *sname,
                     uint32_t tdir, const char *tname, unsigned int flags,
                     int defer, filsys_inode_t *tip_saved,
                     struct rename_inodes *b) {
    filsys_inode_t *sdirip = &b->sdirip, *sip = &b->sip, *tdirip = &b->tdirip;
    filsys_inode_t *other = &b->other, *tip = &b->tip;
    if (flags & ~FS_RENAME_NOREPLACE) return -EINVAL;   /* EXCHANGE/unknown unsupported */
    /* "." and ".." name a directory's own links, which rename would break */
    if (!strcmp(sname, ".") || !strcmp(sname, "..") ||
        !strcmp(tname, ".") || !strcmp(tname, ".."))
        return -EINVAL;
    int rc = read_inode(fs, sdir, sdirip);
    if (rc) return rc;
    uint32_t sino;
    rc = dir_lookup(fs, sdirip, sname, &sino);
    if (rc) return rc;
    /* a name renamed to itself is a no-op, but only once the name exists */
    if (sdir == tdir && !strcmp(sname, tname)) return 0;
    if (read_inode(fs, sino, sip)) return -EIO;

    int isdir = mode_is_dir(fs->fs, sip);
    if (read_inode(fs, tdir, tdirip)) return -EIO;
    if (!mode_is_dir(fs->fs, tdirip)) return -ENOTDIR;
    if (flagged(sip) || flagged(sdirip) || (tdirip->flags & FILSYS_FL_IMMUTABLE))
        return -EPERM;

    /* Every check that can fail without mutating goes here, before the first
     * persistent change: a directory must not be renamed into its own subtree
     * (that would form a cycle). */
    if (isdir) {
        int a = dir_ancestor(fs, sino, tdir);
        if (a == 1) return -EINVAL;   /* would form a cycle */
        if (a < 0) return a;          /* cannot verify: fail closed */
    }
    /* A moved directory's ".." follows it only if it named the parent the name
     * leaves.  A directory linked elsewhere may have its ".." in a third
     * parent, which keeps it, and neither sdir's count nor tdir's changes. */
    int move_dotdot = isdir && sdir != tdir && dotdot_of(fs, sino) == sdir;
    /* The new name is added before the old one goes, and a moved ".." adds to
     * the new parent (unless it replaces a directory there). */
    if (links_full(fs, sip))
        return -EMLINK;
    if (move_dotdot && links_full(fs, tdirip)) {
        uint32_t there;
        if (dir_lookup(fs, tdirip, tname, &there) != 0)
            return -EMLINK;
    }

    /* Overwrite an existing target.  Enforce the POSIX type rules: a directory
     * may only replace another directory (and then only an empty one), and a
     * non-directory may only replace a non-directory. */
    uint32_t tino = 0;
    int had_target = 0;
    int tisdir = 0;                    /* the removed target was a directory */
    uint32_t tup = 0;                  /* the parent its ".." counted, if it is freed */
    int free_target = 0;               /* orphaned target to free at commit */
    if (dir_lookup(fs, tdirip, tname, &tino) == 0) {
        if (flags & FS_RENAME_NOREPLACE) return -EEXIST;   /* don't clobber */
        if (tino == sino) return 0;   /* already there */
        if (read_inode(fs, tino, tip)) return -EIO;
        if (flagged(tip) || flagged(tdirip))
            return -EPERM;
        tisdir = mode_is_dir(fs->fs, tip);
        if (isdir && !tisdir) return -ENOTDIR;   /* directory over a file */
        if (!isdir && tisdir) return -EISDIR;    /* file over a directory */
        if (tisdir) {
            int e = dir_is_empty(fs, tino);
            if (e < 0) return e;
            if (!e) return -ENOTEMPTY;
        }
        *tip_saved = *tip;
        had_target = 1;
        /* ---- validation/mutation line: no persistent write above ---- */
        /* Drop the target's name now, but defer freeing its blocks and inode
         * until the rename is committed below.  A replaced file loses its link
         * count and is freed only if it reaches zero; a replaced directory is
         * orphaned by the removal and freed outright.  Nothing is freed yet, so
         * a rollback that re-adds the name and rewrites tip_saved stays clean. */
        rc = dir_remove(fs, tdirip, tname);
        if (rc) return rc;
        if (tisdir && tip->nlink <= 2) {
            /* its "." and this name: orphaned, freed at commit, and the parent
             * its ".." named loses that reference then */
            tup = dotdot_of(fs, tino);
            if (tup == 0) tup = tdir;
            free_target = 1;
        } else {
            /* a file, or an empty directory still linked elsewhere: one name
             * fewer; a directory keeps its ".." and its parent's count */
            tip->nlink--;
            rc = write_inode(fs, tino, tip);
            if (rc) {
                /* rollback: the link-count decrement didn't persist, so re-add
                 * the name.  The re-add's result is unchecked: if it fails, the
                 * target's name is gone but its on-disk link count is unchanged,
                 * leaving an orphaned inode (B); there is no cheaper recovery,
                 * and a full unwind is the deferred transaction object. */
                dir_add(fs, tdirip, tino, tname);
                return rc;
            }
            free_target = tip->nlink == 0;
        }
    }

    /* The mutations that follow are not transactional (a non-journaled
     * filesystem has no atomic rename): each is checked, and the preceding
     * steps are unwound best-effort on failure.  Every rollback below leaves at
     * worst an orphaned inode (B) or a link-count mismatch (C) -- never
     * aliasing, because the replaced target is freed only at the end (its
     * blocks are still referenced until then).  The unwind calls' results are
     * deliberately unchecked: each failure is unrepresentable -- there is no
     * recovery cheaper than the recoverable state it leaves, and a full unwind
     * is the deferred transaction object. */
    rc = link_name(fs, sino, tdir, tname);
    if (rc) {
        if (had_target) {
            /* rollback: re-add the removed target's name and inode (B/C at
             * worst; unchecked, per the policy above). */
            dir_add(fs, tdirip, tino, tname);
            write_inode(fs, tino, tip_saved);
        }
        return rc;
    }

    rc = unlink_name(fs, sdir, sname, 0, 1);
    if (rc) {
        unlink_name(fs, tdir, tname, 0, 1);   /* rollback: withdraw the link just added */
        if (had_target) {
            /* rollback: restore the removed target's name and inode (B/C). */
            dir_add(fs, tdirip, tino, tname);
            write_inode(fs, tino, tip_saved);
        }
        return rc;
    }

    if (isdir) {
        /* Moving a directory: fix the two parents' link counts and rewrite the
         * moved directory's '..' entry to point at its new parent.  Unlike the
         * link/unlink steps above, these fixups are deliberately *not* unwound
         * on failure: a failure here leaves only a link-count / ".."
         * inconsistency (class C) that fsck repairs -- never block aliasing
         * (D) -- and unwinding them would itself be a multi-step best-effort
         * that can fail the same way.  The crash-prefix test confirms every
         * prefix here stays alias-free (dup==0) and salvage-recoverable. */
        /* Counts go up before the ".." they count is written, and down only
         * after it is gone, so every crash prefix leaves a count high (fsck
         * repairs it), never short.  tdirip was read before filsys_link_in,
         * which rewrote the target directory's inode (its size grew to hold
         * the new entry): re-read it so the bump does not clobber that. */
        if (move_dotdot && read_inode(fs, tdir, tdirip) == 0) {
            tdirip->nlink++;
            rc = write_inode(fs, tdir, tdirip);
            if (rc) return rc;
        }
        if (move_dotdot && read_inode(fs, sino, other) == 0) {
            rc = dir_remove(fs, other, "..");
            if (rc) return rc;
            rc = dir_add(fs, other, tdir, "..");
            if (rc) return rc;
        }
        if (move_dotdot) {
            if (read_inode(fs, sdir, other) == 0) {
                if (other->nlink > 1) other->nlink--;
                rc = write_inode(fs, sdir, other);
                if (rc) return rc;
            }
        }
    }

    /* Commit: the new name is in place and the old one is gone.  Only now free
     * the replaced target we orphaned above (tip_saved still holds its blocks).
     * On a failure here it stays an orphan -- a recoverable leak, not aliasing. */
    if (free_target) {
        if (defer && !tisdir) {
            /* hard_remove: the replaced target is still open.  Its nlink is
             * already persisted at 0 (for a file), so keep its mode non-zero --
             * mode != 0 is the on-disk invariant that stops ialloc from handing
             * the number back out -- and defer the block/inode free to a later
             * filsys_free_ino.  Clearing mode here would let the next create()
             * alias the still-open handle.  A directory is not deferred: it
             * goes now, as with rmdir, so nothing can be made inside it. */
            ;
        } else {
            /* commit: tear the orphaned target down.  On failure it stays an
             * orphan -- a recoverable leak (B), not aliasing. */
            (void)inode_destroy(fs, tino, tip_saved);
        }
    }
    /* A freed directory's ".." counted its parent (tdir, unless it was linked
     * from elsewhere); with the directory gone (or orphaned, deferred) that
     * parent loses the reference.  Lowered last, so that a crash before it
     * leaves the count one high, never short. */
    if (tup && read_inode(fs, tup, other) == 0 && other->nlink > 1) {
        other->nlink--;
        rc = write_inode(fs, tup, other);
        if (rc) return rc;
    }
    rc = touch(fs, sdir, 1);
    if (rc) return rc;
    return sdir == tdir ? 0 : touch(fs, tdir, 1);
}

static int rename_with(filsys_t *fs, uint32_t sdir, const char *sname,
                       uint32_t tdir, const char *tname, unsigned int flags,
                       int defer, filsys_inode_t *tip_saved) {
    struct rename_inodes *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = rename_on(fs, sdir, sname, tdir, tname, flags, defer, tip_saved, b);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

int filsys_rename_in(filsys_t *fs, uint32_t sdir, const char *sname,
                      uint32_t tdir, const char *tname, unsigned int flags, int defer) {
    /* the replaced target as it was: with the others, too much for a
     * kernel's stack */
    filsys_inode_t *saved = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *saved, 1);
    if (!saved)
        return -ENOMEM;
    int rc = rename_with(fs, sdir, sname, tdir, tname, flags, defer, saved);
    filsys_free(FILSYS_AL_SCRATCH, saved, sizeof *saved);
    return rc;
}

/* Shared truncate body: shrink or extend inode `ino` (whose decoded state is
 * `ip`) to `size` bytes.  Extension is a no-op (holes read back as zero). */
static int truncate_inode(filsys_t *fs, uint32_t ino, filsys_inode_t *ip, off_t size)
{
    uint8_t *zeros = filsys_scratch(fs->fs, SC_TRUNCATE_INODE_ZEROS, filsys_bufsize(fs->fs));
    if (!zeros)
        return -ENOMEM;

    /* Reject sizes the format cannot address, rather than wrap a 5 GiB request
     * to 1 GiB via the uint32_t cast below (V7's ceiling is ~1.08 GB). */
    if (size < 0 || (uint64_t)size > maxfile(fs))
        return -EFBIG;
    uint64_t newsize = (uint64_t)size, oldsize = ip->size;
    if (newsize == oldsize) return 0;

    /* Shrink in place: zero the partial tail of the last surviving block, free
     * the blocks strictly past the new end, and leave everything else alone. */
    if (newsize < oldsize) {
        uint32_t bsize = fs->ops->blocksize(&fs->fs->desc);
        filsys_bno_t last = newsize ? filsys_div(newsize - 1, bsize) : 0;
        filsys_bno_t blk_end = newsize ? (last + 1) * bsize : 0;
        filsys_bno_t tail = oldsize < blk_end ? oldsize : blk_end;
        /* Zero the partial tail of the last surviving block through the file
         * layer, so word-addressed backends (PDP-7, 128-byte logical blocks)
         * pack the zeros correctly.  Skip it if that block is a hole -- it
         * already reads as zero and file_write would only allocate it. */
        if (newsize < tail) {
            filsys_bno_t bno;
            if (bmap(fs, ip, last, 0, &bno) == 0 && bno != 0) {
                memset(zeros, 0, filsys_bufsize(fs->fs));
                ssize_t w = file_write(fs, ip, zeros, tail - newsize, newsize);
                if (w < 0) return (int)w;
            }
        }
        filsys_blklist_t *bl = NULL;
        int rc = itrunc_from(fs, ip, newsize ? last + 1 : 0, &bl);
        if (rc) {
            filsys_blklist_discard(bl);
            return rc;
        }
        ip->size = newsize;
        if (fs->inode->trim_tail)
            rc = fs->inode->trim_tail(fs->fs, ip, oldsize, bl);
        if (!rc)
            rc = write_inode(fs, ino, ip);
        if (rc) {
            filsys_blklist_discard(bl);
            return rc;
        }
        filsys_blklist_release(bl);   /* shrunk inode persisted: drop ownership */
        return filsys_blklist_drain(fs->fs, bl);
    }

    if (fs->inode->widen_tail) {   /* the old last block stops being it */
        int rc = fs->inode->widen_tail(fs->fs, ip);
        if (rc == -ENOSPC && fs->inode->grow_tail) {
            rc = fs->inode->grow_tail(fs->fs, ip, (uint64_t)newsize);
            if (!rc)
                return write_inode(fs, ino, ip);
        }
        if (rc)
            return rc;
    }
    ip->size = newsize;
    if (fs->inode->trim_tail) {
        int rc = fs->inode->trim_tail(fs->fs, ip, UINT64_MAX, NULL);
        if (rc)
            return rc;
    }
    return write_inode(fs, ino, ip);
}

int filsys_truncate_ino(filsys_t *fs, uint32_t ino, off_t size) {
    filsys_inode_t ip;
    int rc = read_inode(fs, ino, &ip);
    if (rc) return rc;
    if (mode_is_dir(fs->fs, &ip))
        return -EISDIR;   /* cutting a directory loses its entries' inodes */
    if (flagged(&ip))
        return -EPERM;
    rc = truncate_inode(fs, ino, &ip, size);
    return rc ? rc : touch(fs, ino, 1);
}

int filsys_stat_ino(filsys_t *fs, uint32_t ino, filsys_stat_t *st) {
    filsys_inode_t ip;
    int rc = read_inode(fs, ino, &ip);
    if (rc) return rc;
    return filsys_stat_inode(fs, &ip, st);
}

int filsys_bmap_ino(filsys_t *fs, uint32_t ino, uint64_t off, uint64_t len,
                    uint64_t *paddr, uint64_t *plen, int *type)
{
    filsys_inode_t ip;
    int rc = read_inode(fs, ino, &ip);
    if (rc) return rc;
    uint32_t bsize = fs->ops->blocksize(&fs->fs->desc);
    filsys_bno_t lbn = filsys_div((unsigned long long)off, bsize);
    uint32_t boff = filsys_mod((unsigned long long)off, bsize);

    filsys_bno_t bno;
    rc = bmap(fs, &ip, lbn, 0, &bno);
    if (rc) return rc;

    *type  = bno ? FILSYS_BMAP_MAPPED : FILSYS_BMAP_HOLE;
    *paddr = (uint64_t)bno * bsize + boff;
    *plen  = bsize - boff;
    if (*plen > len)
        *plen = len;

    /* Extend the run while the next logical block maps to the next consecutive
     * physical block (a mapped run) or to another hole. */
    filsys_bno_t cur = lbn + 1;
    filsys_bno_t expect = bno ? bno + 1 : 0;
    while (*plen < len) {
        filsys_bno_t nb;
        if (bmap(fs, &ip, cur, 0, &nb))
            break;                       /* can't walk further: end the extent */
        if (nb != expect)
            break;                       /* hole/mapped transition, or non-contiguous */
        uint64_t chunk = bsize;
        if (*plen + chunk > len)
            chunk = len - *plen;
        *plen += chunk;
        cur++;
        expect = nb ? nb + 1 : 0;
    }
    return 0;
}

ssize_t filsys_readlink_ino(filsys_t *fs, uint32_t ino, char *buf, size_t size) {
    if (!fs->fs->desc.iflnk)
        return -ENOSYS;   /* this edition predates symlinks */
    filsys_inode_t ip;
    int rc = read_inode(fs, ino, &ip);
    if (rc) return rc;
    if ((ip.mode & fs->fs->desc.ifmt) != fs->fs->desc.iflnk)
        return -EINVAL;
    size_t n = ip.size < size ? ip.size : size;
    if (n == 0)
        return 0;
    return file_read(fs, &ip, (uint8_t *)buf, n, 0);
}

int filsys_symlink_in(filsys_t *fs, const char *target, uint32_t dir,
                      const char *name) {
    if (!fs->fs->desc.iflnk)
        return -ENOSYS;   /* this edition predates symlinks */
    int rc = uidgid_fit(fs, fs->uid, fs->gid);
    if (rc) return rc;
    filsys_inode_t ddir;
    rc = read_inode(fs, dir, &ddir);
    if (rc) return rc;
    rc = preflight_create(fs, &ddir, name);
    if (rc) return rc;
    /* ---- validation/mutation line: no persistent write above ---- */
    uint32_t nino;
    filsys_inode_t nip;
    rc = inode_create(fs, 0777, fs->uid, fs->gid, FILSYS_FT_LNK, 0, &nino, &nip);
    if (rc) return rc;
    /* The target is the file's data (a "slow" symlink), unless the format
     * keeps a short one in the inode. */
    ssize_t w;
    int done;
    if (fs->inode->inline_write &&
        fs->inode->inline_write(fs->fs, &nip, target, strlen(target), &done))
        w = done ? done : (ssize_t)strlen(target);
    else
        w = file_write(fs, &nip, (const uint8_t *)target, strlen(target), 0);
    if (w != (ssize_t)strlen(target)) {
        /* rollback: inode_destroy truncates before clearing, so the target's
         * blocks go back to the allocator.  The hand-rolled cleanup this
         * replaced cleared the inode and freed its number while leaving the
         * blocks referenced by nothing -- a leak (B) on every failed symlink. */
        (void)inode_destroy(fs, nino, &nip);
        return w < 0 ? (int)w : -EIO;
    }
    rc = dir_add(fs, &ddir, nino, name);
    if (rc) {
        /* rollback: same contract as filsys_create -- confirm the name is gone
         * before freeing the inode, and keep the inode live if it isn't. */
        if (withdraw_name(fs, dir, name, nino) == 0)
            (void)inode_destroy(fs, nino, &nip);
        return rc;
    }
    return touch(fs, dir, 1);
}

int filsys_chmod_ino(filsys_t *fs, uint32_t ino, mode_t mode) {
    filsys_inode_t ip;
    int rc = read_inode(fs, ino, &ip);
    if (rc) return rc;
    if (flagged(&ip))
        return -EPERM;
    ip.mode = mode_chmod(fs->fs, ip.mode, mode);
    changed_now(fs, &ip);
    return write_inode(fs, ino, &ip);
}

int filsys_chown_ino(filsys_t *fs, uint32_t ino, uid_t uid, gid_t gid) {
    if (uidgid_fit(fs, uid == (uid_t)-1 ? 0 : uid, gid == (gid_t)-1 ? 0 : gid))
        return -EINVAL;
    filsys_inode_t ip;
    int rc = read_inode(fs, ino, &ip);
    if (rc) return rc;
    if (flagged(&ip))
        return -EPERM;
    if (uid != (uid_t)-1) ip.uid = (uint32_t)uid;
    if (gid != (gid_t)-1) ip.gid = (uint32_t)gid;
    changed_now(fs, &ip);
    return write_inode(fs, ino, &ip);
}

int filsys_utimens_nsec_ino(filsys_t *fs, uint32_t ino, const int64_t sec[2],
                            const uint32_t nsec[2]) {
    for (int i = 0; sec && i < 2; i++)
        if (nsec[i] > 999999999u && nsec[i] != FILSYS_NSEC_NOW &&
            nsec[i] != FILSYS_NSEC_OMIT)
            return -EINVAL;
    filsys_inode_t ip;
    int rc = read_inode(fs, ino, &ip);
    if (rc) return rc;
    if (flagged(&ip))
        return -EPERM;
    changed_now(fs, &ip);
    for (int i = 0; i < 2; i++) {
        int64_t *t = i ? &ip.mtime : &ip.atime;
        uint32_t *ns = i ? &ip.mtime_nsec : &ip.atime_nsec;
        if (!sec || nsec[i] == FILSYS_NSEC_NOW) {
            *t = ip.ctime;
            *ns = ip.ctime_nsec;
        } else if (nsec[i] != FILSYS_NSEC_OMIT) {
            *t = sec[i];
            *ns = nsec[i];
        }
    }
    return write_inode(fs, ino, &ip);
}

int filsys_utimens_ino(filsys_t *fs, uint32_t ino, const int64_t tv[2]) {
    int64_t sec[2] = { 0, 0 };
    uint32_t nsec[2] = { 0, 0 };
    for (int i = 0; tv && i < 2; i++) {
        if (tv[i] == FILSYS_UTIME_NOW)
            nsec[i] = FILSYS_NSEC_NOW;
        else if (tv[i] == FILSYS_UTIME_OMIT)
            nsec[i] = FILSYS_NSEC_OMIT;
        else
            sec[i] = tv[i];
    }
    return filsys_utimens_nsec_ino(fs, ino, tv ? sec : NULL, nsec);
}

int filsys_statfs(filsys_t *fs, filsys_statfs_t *st) {
    memset(st, 0, sizeof(*st));
    st->bsize = fs->ops->blocksize(&fs->fs->desc);
    fs->ops->statfs(fs->fs, st);
    st->namemax = fs->fs->desc.max_namlen;
    return 0;
}
