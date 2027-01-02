/* fuse_core.c - the FUSE-free callback bodies (see fuse_core.h).
 *
 * SPDX-License-Identifier: ISC */
#include <config.h>
#include "fuse_core.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef HAVE_SYS_SYSMACROS_H
#include <sys/sysmacros.h>
#endif

/* Open-handle table (the hard_remove pin, moved here from the engine).  Entries
 * are keyed by inode number and carry a refcount; the table doubles on demand. */
static int open_reserve(fuse_mount_t *m) {
    if (m->nopen < m->nopen_cap)
        return 0;
    int newcap = m->nopen_cap ? m->nopen_cap * 2 : 16;
    fuse_open_t *n = realloc(m->open, (size_t)newcap * sizeof *n);
    if (!n)
        return -ENFILE;
    m->open = n;
    m->nopen_cap = newcap;
    return 0;
}

int fuse_open_track(fuse_mount_t *m, uint32_t ino) {
    for (int i = 0; i < m->nopen; i++)
        if (m->open[i].ino == ino) {
            m->open[i].refs++;
            return 0;
        }
    if (open_reserve(m) != 0)
        return -ENFILE;
    m->open[m->nopen].ino = ino;
    m->open[m->nopen].refs = 1;
    m->nopen++;
    return 0;
}

int fuse_open_refs(const fuse_mount_t *m, uint32_t ino) {
    for (int i = 0; i < m->nopen; i++)
        if (m->open[i].ino == ino)
            return m->open[i].refs;
    return 0;
}

int fuse_open_release(fuse_mount_t *m, uint32_t ino) {
    for (int i = 0; i < m->nopen; i++) {
        if (m->open[i].ino != ino)
            continue;
        if (--m->open[i].refs > 0)
            return 0;
        /* Last close: if the inode was unlinked-while-open (nlink 0, mode
         * preserved), free it now.  Keep the entry until the free commits, so a
         * fault-injected failure is retried at drain time rather than stranding
         * a half-truncated inode nothing can find. */
        int rc = 0;
        filsys_inode_t ip;
        if (filsys_read_inode(m->fs, ino, &ip) == 0 && ip.nlink <= 0) {
            rc = filsys_free_ino(m->fs, ino);
            fuse_gen_bump(m, ino);
        }
        if (rc == 0) {
            m->open[i] = m->open[m->nopen - 1];
            m->nopen--;
        }
        return rc;
    }
    return 0;   /* not tracked: nothing to release */
}

void fuse_open_drain(fuse_mount_t *m) {
    /* A forced unmount may not send release for every open fd; free any
     * unlinked-but-open inode now.  A process killed by SIGKILL never reaches
     * this, so such orphans must stay recoverable by fsck (check.c). */
    for (int i = 0; i < m->nopen; i++) {
        filsys_inode_t ip;
        if (filsys_read_inode(m->fs, m->open[i].ino, &ip) == 0 && ip.nlink <= 0)
            filsys_free_ino(m->fs, m->open[i].ino);
    }
    free(m->open);
    m->open = NULL;
    m->nopen = m->nopen_cap = 0;
    free(m->gen);
    m->gen = NULL;
    m->ngen = 0;
}

uint32_t fuse_gen(const fuse_mount_t *m, uint32_t ino) {
    return ino < m->ngen ? m->gen[ino] : 0;
}

void fuse_gen_bump(fuse_mount_t *m, uint32_t ino) {
    if (ino >= m->ngen) {
        uint32_t n = m->ngen ? m->ngen : 64;
        while (n <= ino)
            n *= 2;
        uint32_t *g = realloc(m->gen, (size_t)n * sizeof *g);
        if (!g)
            return;   /* the number keeps its generation: only a stale cache */
        memset(g + m->ngen, 0, (size_t)(n - m->ngen) * sizeof *g);
        m->gen = g;
        m->ngen = n;
    }
    m->gen[ino]++;
}

static void set_times(core_attr_t *st, const filsys_stat_t *s)
{
#if defined(_WIN32) || defined(HAVE_STRUCT_STAT_ST_ATIM)
    st->st_atim.tv_sec = s->atime;
    st->st_mtim.tv_sec = s->mtime;
    st->st_ctim.tv_sec = s->ctime;
    st->st_atim.tv_nsec = s->atime_nsec;
    st->st_mtim.tv_nsec = s->mtime_nsec;
    st->st_ctim.tv_nsec = s->ctime_nsec;
#else
    st->st_atime = s->atime;
    st->st_mtime = s->mtime;
    st->st_ctime = s->ctime;
#ifdef HAVE_STRUCT_STAT_ST_ATIMESPEC
    st->st_atimespec.tv_nsec = s->atime_nsec;
    st->st_mtimespec.tv_nsec = s->mtime_nsec;
    st->st_ctimespec.tv_nsec = s->ctime_nsec;
#endif
#endif
#ifdef _WIN32
    /* most formats record no creation time */
    st->st_birthtim = st->st_mtim;
    if (s->birthtime) {
        st->st_birthtim.tv_sec = s->birthtime;
        st->st_birthtim.tv_nsec = s->birthtime_nsec;
    }
#elif defined(HAVE_STRUCT_STAT_ST_BIRTHTIME)
    st->st_birthtime = s->birthtime ? s->birthtime : s->mtime;
#endif
}

/* Fill a POSIX struct stat from the engine's plain-integer attributes. */
static int fill_stat(filsys_t *fs, const filsys_inode_t *ip, core_attr_t *st)
{
    filsys_stat_t s;
    int rc = filsys_stat_inode(fs, ip, &s);
    if (rc)
        return rc;
    memset(st, 0, sizeof(*st));
    st->st_ino   = s.ino;
    st->st_mode  = s.mode;
    st->st_nlink = s.nlink;
    st->st_uid   = s.uid;
    st->st_gid   = s.gid;
    st->st_size  = s.size;
    if (s.rdev)
        st->st_rdev = makedev(s.rdev_major, s.rdev_minor);
    set_times(st, &s);
    st->st_blksize = s.blksize;
    st->st_blocks  = (s.bytes + 511) / 512;
    return 0;
}

static int fill_stat_ino(filsys_t *fs, uint32_t ino, core_attr_t *st)
{
    filsys_inode_t ip;
    int rc = filsys_read_inode(fs, ino, &ip);
    if (rc)
        return rc;
    return fill_stat(fs, &ip, st);
}

int fuse_op_getattr(fuse_ctx_t *c, const char *path, core_attr_t *st)
{
    filsys_inode_t ip;
    uint32_t ino;
    int rc = filsys_lookup(c->fs, path, &ino, &ip);
    if (rc)
        return rc;
    return fill_stat(c->fs, &ip, st);
}

int fuse_op_getattr_ino(fuse_ctx_t *c, uint64_t fh, core_attr_t *st)
{
    return fill_stat_ino(c->fs, (uint32_t)fh, st);
}

int fuse_op_readdir(fuse_ctx_t *c, const char *path, fuse_emit_t emit,
                      void *arg)
{
    uint32_t ino;
    int rc = filsys_lookup(c->fs, path, &ino, NULL);
    if (rc)
        return rc;
    filsys_iter_t it;
    rc = filsys_dir_seek(c->fs, ino, 0, &it);
    if (rc)
        return rc;
    uint32_t eino;
    const char *name;
    uint16_t namlen;
    uint64_t next_off;
    while ((rc = filsys_dir_next(&it, &eino, &name, &namlen, &next_off)) == 1) {
        core_attr_t st;
        filsys_inode_t eip;
        if (filsys_read_inode(c->fs, eino, &eip) == 0)
            fill_stat(c->fs, &eip, &st);
        else
            memset(&st, 0, sizeof(st));
        char namebuf[FILSYS_NAMEBUF];
        memcpy(namebuf, name, namlen);
        namebuf[namlen] = 0;
        if (emit(arg, namebuf, &st, next_off))
            break;
    }
    filsys_dir_release(&it);
    return 0;
}

int fuse_op_open(fuse_ctx_t *c, const char *path, int flags, uint64_t *fh)
{
    filsys_inode_t ip;
    uint32_t ino;
    int rc = filsys_lookup(c->fs, path, &ino, &ip);
    if (rc)
        return rc;
    core_attr_t st;
    fill_stat(c->fs, &ip, &st);
    if (S_ISDIR(st.st_mode))
        return -EISDIR;
    if ((flags & O_ACCMODE) != O_RDONLY && filsys_is_readonly(c->fs))
        return -EROFS;
    *fh = ino;   /* read/write use the ino, so the fd outlives the directory entry */
    return fuse_open_track(c->mount, ino);   /* track the handle for hard_remove */
}

int fuse_op_read(fuse_ctx_t *c, uint64_t fh, char *buf, size_t size,
                   off_t off)
{
    return (int)filsys_read_ino(c->fs, (uint32_t)fh, buf, size, off);
}

int fuse_op_write(fuse_ctx_t *c, uint64_t fh, const char *buf,
                    size_t size, off_t off)
{
    return (int)filsys_write_ino(c->fs, (uint32_t)fh, buf, size, off);
}

int fuse_op_readlink(fuse_ctx_t *c, const char *path, char *buf, size_t size)
{
    ssize_t n = filsys_readlink(c->fs, path, buf, size);
    if (n < 0)
        return (int)n;
    if (n < (ssize_t)size)
        buf[n] = '\0';   /* filsys_readlink returns the target without a NUL */
    return 0;
}

int fuse_op_create(fuse_ctx_t *c, const char *path, mode_t mode, uint64_t *fh)
{
    /* The kernel's create is a combined open: return the new inode so the
     * adapter can stash it in fi->fh for the read/write that follow. */
    uint32_t ino;
    int rc = filsys_create(c->fs, path, mode, c->uid, c->gid, &ino);
    if (rc)
        return rc;
    *fh = ino;
    return fuse_open_track(c->mount, ino);   /* track the handle for hard_remove */
}

int fuse_op_mkdir(fuse_ctx_t *c, const char *path, mode_t mode)
{
    return filsys_mkdir(c->fs, path, mode, c->uid, c->gid);
}

int fuse_op_mknod(fuse_ctx_t *c, const char *path, mode_t mode, dev_t rdev)
{
    /* The volume's own device word.  A number it cannot hold is refused, not
     * masked: a major of 300 would otherwise silently become 44. */
    uint64_t word;
    int rc = filsys_devword(c->fs, major(rdev), minor(rdev), &word);
    return rc ? rc : filsys_mknod(c->fs, path, mode, word, c->uid, c->gid);
}

int fuse_op_symlink(fuse_ctx_t *c, const char *target, const char *linkpath)
{
    return filsys_symlink(c->fs, target, linkpath);
}

int fuse_op_unlink(fuse_ctx_t *c, const char *path)
{
    /* Defer the free if the inode is still open (hard_remove): the engine then
     * leaves it orphaned and it is freed on the last release. */
    uint32_t ino;
    int defer = filsys_lookup(c->fs, path, &ino, NULL) == 0 &&
                fuse_open_refs(c->mount, ino) > 0;
    return filsys_unlink(c->fs, path, defer);
}

int fuse_op_rmdir(fuse_ctx_t *c, const char *path)
{
    return filsys_rmdir(c->fs, path);
}

int fuse_op_link(fuse_ctx_t *c, const char *from, const char *to)
{
    return filsys_link(c->fs, from, to);
}

/* The rename flags as the engine takes them: Linux's values, where
 * RENAME_NOREPLACE is 1 and RENAME_EXCHANGE 2.  macFUSE passes Darwin's
 * renamex_np flags, where the no-replace flag is RENAME_EXCL, 4 (RENAME_SWAP
 * is 2, as RENAME_EXCHANGE): left as it was, a no-replace rename on a Mac
 * failed EINVAL. */
static unsigned int rename_flags(unsigned int flags)
{
#ifdef __APPLE__
    enum { DARWIN_RENAME_EXCL = 4, ENGINE_NOREPLACE = 1 };
    if (flags & DARWIN_RENAME_EXCL)
        flags = (flags & ~(unsigned int)DARWIN_RENAME_EXCL) | ENGINE_NOREPLACE;
#endif
    return flags;
}

int fuse_op_rename(fuse_ctx_t *c, const char *from, const char *to,
                     unsigned int flags)
{
    /* Defer the free of a replaced target that is still open. */
    uint32_t tino;
    int defer = filsys_lookup(c->fs, to, &tino, NULL) == 0 &&
                fuse_open_refs(c->mount, tino) > 0;
    return filsys_rename(c->fs, from, to, rename_flags(flags), defer);
}

int fuse_op_chmod(fuse_ctx_t *c, const char *path, mode_t mode)
{
    return filsys_chmod(c->fs, path, mode);
}

int fuse_op_chown(fuse_ctx_t *c, const char *path, uid_t uid, gid_t gid)
{
    return filsys_chown(c->fs, path, uid, gid);
}

int fuse_op_truncate(fuse_ctx_t *c, const char *path, off_t size)
{
    return filsys_truncate(c->fs, path, size);
}

int fuse_op_truncate_ino(fuse_ctx_t *c, uint64_t fh, off_t size)
{
    return filsys_truncate_ino(c->fs, (uint32_t)fh, size);
}

static const int64_t *utimes_of(const struct timespec tv[2], int64_t t[2],
                                uint32_t ns[2])
{
    if (!tv)
        return NULL;
    for (int i = 0; i < 2; i++) {
        t[i] = (int64_t)tv[i].tv_sec;
        if (tv[i].tv_nsec == UTIME_NOW)
            ns[i] = FILSYS_NSEC_NOW;
        else if (tv[i].tv_nsec == UTIME_OMIT)
            ns[i] = FILSYS_NSEC_OMIT;
        else if (tv[i].tv_nsec >= 0 && tv[i].tv_nsec <= 999999999)
            ns[i] = (uint32_t)tv[i].tv_nsec;
        else    /* NetBSD's librefuse has -1 for a time that is not set */
            ns[i] = t[i] == -1 ? FILSYS_NSEC_OMIT : 0;
    }
    return t;
}

int fuse_op_utimens(fuse_ctx_t *c, const char *path,
                      const struct timespec tv[2])
{
    int64_t t[2];
    uint32_t ns[2] = { 0, 0 };
    const int64_t *sec = utimes_of(tv, t, ns);
    return filsys_utimens_nsec(c->fs, path, sec, ns);
}

/* The same three through an open file's handle: an unlinked open file has no
 * path (nullpath_ok), so fchmod, fchown and futimens reach it this way. */
int fuse_op_chmod_ino(fuse_ctx_t *c, uint64_t fh, mode_t mode)
{
    return filsys_chmod_ino(c->fs, (uint32_t)fh, mode);
}

int fuse_op_chown_ino(fuse_ctx_t *c, uint64_t fh, uid_t uid, gid_t gid)
{
    return filsys_chown_ino(c->fs, (uint32_t)fh, uid, gid);
}

int fuse_op_utimens_ino(fuse_ctx_t *c, uint64_t fh, const struct timespec tv[2])
{
    int64_t t[2];
    uint32_t ns[2] = { 0, 0 };
    const int64_t *sec = utimes_of(tv, t, ns);
    return filsys_utimens_nsec_ino(c->fs, (uint32_t)fh, sec, ns);
}

int fuse_op_statfs(fuse_ctx_t *c, core_vfs_t *st)
{
    filsys_statfs_t s;
    int rc = filsys_statfs(c->fs, &s);
    if (rc)
        return rc;
    memset(st, 0, sizeof(*st));
    st->f_bsize = st->f_frsize = s.bsize;
    st->f_blocks = s.blocks;
    st->f_bfree = s.bfree;
    st->f_bavail = s.bavail;
    st->f_files = s.files;
    st->f_ffree = s.ffree;
    st->f_namemax = s.namemax;
    return 0;
}

static int access_ip(fuse_ctx_t *c, const filsys_inode_t *ip, int mask);

int fuse_op_access(fuse_ctx_t *c, const char *path, int mask)
{
    filsys_inode_t ip;
    uint32_t ino;
    int rc = filsys_lookup(c->fs, path, &ino, &ip);
    return rc ? rc : access_ip(c, &ip, mask);
}

int fuse_op_flush(fuse_ctx_t *c)
{
    /* Data blocks go straight to the image, but the free list and superblock
     * are batched; flush on close(2) to persist them. */
    return filsys_sync(c->fs);
}

int fuse_op_fsync(fuse_ctx_t *c)
{
    return filsys_sync(c->fs);
}

int fuse_op_release(fuse_ctx_t *c, uint64_t fh)
{
    return fuse_open_release(c->mount, (uint32_t)fh);
}

/* ---- node-anchored bodies ------------------------------------------------ */

int fuse_op_lookup(fuse_ctx_t *c, uint32_t dir, const char *name, core_attr_t *st)
{
    uint32_t ino;
    int rc = filsys_walk(c->fs, dir, name, &ino);
    if (rc)
        return rc;
    return fill_stat_ino(c->fs, ino, st);
}

int fuse_op_open_ino(fuse_ctx_t *c, uint32_t ino, int flags)
{
    filsys_inode_t ip;
    int rc = filsys_read_inode(c->fs, ino, &ip);
    if (rc)
        return rc;
    if (filsys_is_dir(c->fs, &ip))
        return -EISDIR;
    if ((flags & O_ACCMODE) != O_RDONLY && filsys_is_readonly(c->fs))
        return -EROFS;
    /* libfuse 3 asks the kernel for atomic O_TRUNC, which then sends the
     * truncation with the open, not as a setattr of its own. */
    if ((flags & O_TRUNC) && (flags & O_ACCMODE) != O_RDONLY) {
        rc = filsys_truncate_ino(c->fs, ino, 0);
        if (rc)
            return rc;
    }
    return fuse_open_track(c->mount, ino);
}

int fuse_op_readdir_ino(fuse_ctx_t *c, uint32_t ino, uint64_t off,
                        fuse_emit_t emit, void *arg)
{
    filsys_iter_t it;
    int rc = filsys_dir_seek(c->fs, ino, off, &it);
    if (rc)
        return rc;
    uint32_t eino;
    const char *name;
    uint16_t namlen;
    uint64_t next_off;
    while ((rc = filsys_dir_next(&it, &eino, &name, &namlen, &next_off)) == 1) {
        core_attr_t st;
        if (fill_stat_ino(c->fs, eino, &st))
            memset(&st, 0, sizeof(st));
        char namebuf[FILSYS_NAMEBUF];
        memcpy(namebuf, name, namlen);
        namebuf[namlen] = 0;
        if (emit(arg, namebuf, &st, next_off))
            break;
    }
    filsys_dir_release(&it);
    return rc < 0 ? rc : 0;
}

int fuse_op_readlink_ino(fuse_ctx_t *c, uint32_t ino, char *buf, size_t size)
{
    if (size == 0)
        return -EINVAL;
    ssize_t n = filsys_readlink_ino(c->fs, ino, buf, size - 1);
    if (n < 0)
        return (int)n;
    buf[n] = '\0';
    return 0;
}

/* The permission test of access(2), on an inode. */
static int access_ip(fuse_ctx_t *c, const filsys_inode_t *ip, int mask)
{
    filsys_t *k = c->fs;
    if ((mask & W_OK) && filsys_is_readonly(k))
        return -EROFS;
    /* Check the same POSIX mode stat() reports, not the raw on-disk word: V1
     * and PDP-7 lay their permission bits out differently (V1's owner-read is
     * 010, not 0400), so shifting ip.mode made access() contradict stat().
     * The owners compared are the ones stat() reports: the mounting user's,
     * or with -o owners=disk the inode's. */
    core_attr_t st;
    int rc = fill_stat(k, ip, &st);
    if (rc)
        return rc;
    mode_t pm = st.st_mode;
    int bits;
    if (c->mount->noperm)
        return 0;     /* writes were refused above: the mount is read-only */
    if (c->uid == 0)   /* root: R/W always; X_OK needs an exec bit */
        return (mask & X_OK) && !(pm & 0111) ? -EACCES : 0;
    if (c->uid == st.st_uid)
        bits = (pm >> 6) & 7;               /* owner */
    else if (c->gid == st.st_gid)
        bits = (pm >> 3) & 7;               /* group (primary gid only) */
    else
        bits = pm & 7;                      /* other */
    if ((mask & R_OK) && !(bits & 4)) return -EACCES;
    if ((mask & W_OK) && !(bits & 2)) return -EACCES;
    if ((mask & X_OK) && !(bits & 1)) return -EACCES;
    return 0;
}

int fuse_op_access_ino(fuse_ctx_t *c, uint32_t ino, int mask)
{
    filsys_inode_t ip;
    int rc = filsys_read_inode(c->fs, ino, &ip);
    return rc ? rc : access_ip(c, &ip, mask);
}

/* The entry for `name` in `dir`, just made. */
static int entry_of(fuse_ctx_t *c, uint32_t dir, const char *name, core_attr_t *st)
{
    return fuse_op_lookup(c, dir, name, st);
}

int fuse_op_create_in(fuse_ctx_t *c, uint32_t dir, const char *name, mode_t mode,
                      core_attr_t *st)
{
    uint32_t ino;
    int rc = filsys_create_in(c->fs, dir, name, mode, c->uid, c->gid, &ino);
    if (rc)
        return rc;
    rc = fill_stat_ino(c->fs, ino, st);
    if (rc)
        return rc;
    return fuse_open_track(c->mount, ino);   /* create is an open too */
}

int fuse_op_mkdir_in(fuse_ctx_t *c, uint32_t dir, const char *name, mode_t mode,
                     core_attr_t *st)
{
    int rc = filsys_mkdir_in(c->fs, dir, name, mode, c->uid, c->gid);
    return rc ? rc : entry_of(c, dir, name, st);
}

int fuse_op_mknod_in(fuse_ctx_t *c, uint32_t dir, const char *name, mode_t mode,
                     dev_t rdev, core_attr_t *st)
{
    uint64_t word;                              /* as fuse_op_mknod */
    int rc = filsys_devword(c->fs, major(rdev), minor(rdev), &word);
    if (!rc)
        rc = filsys_mknod_in(c->fs, dir, name, mode, word, c->uid, c->gid);
    return rc ? rc : entry_of(c, dir, name, st);
}

int fuse_op_symlink_in(fuse_ctx_t *c, const char *target, uint32_t dir,
                       const char *name, core_attr_t *st)
{
    int rc = filsys_symlink_in(c->fs, target, dir, name);
    return rc ? rc : entry_of(c, dir, name, st);
}

int fuse_op_link_in(fuse_ctx_t *c, uint32_t ino, uint32_t dir, const char *name,
                    core_attr_t *st)
{
    int rc = filsys_link_in(c->fs, ino, dir, name);
    return rc ? rc : fill_stat_ino(c->fs, ino, st);   /* the same inode: one node */
}

/* Is this name of `ino` its last?  Read before the unlink or rename: if it
 * is and the inode is not open, the engine frees it, and its number may be
 * handed out again (a new generation). */
static int last_name(fuse_ctx_t *c, uint32_t ino)
{
    filsys_inode_t ip;
    return filsys_read_inode(c->fs, ino, &ip) == 0 &&
           (ip.nlink <= 1 || filsys_is_dir(c->fs, &ip));
}

int fuse_op_unlink_in(fuse_ctx_t *c, uint32_t dir, const char *name)
{
    uint32_t ino;
    int rc = filsys_walk(c->fs, dir, name, &ino);
    if (rc)
        return rc;
    int defer = fuse_open_refs(c->mount, ino) > 0;   /* hard_remove */
    int last = last_name(c, ino);
    rc = filsys_unlink_in(c->fs, dir, name, defer);
    if (rc == 0 && last && !defer)
        fuse_gen_bump(c->mount, ino);
    return rc;
}

int fuse_op_rmdir_in(fuse_ctx_t *c, uint32_t dir, const char *name)
{
    uint32_t ino;
    int rc = filsys_walk(c->fs, dir, name, &ino);
    if (rc)
        return rc;
    rc = filsys_rmdir_in(c->fs, dir, name);
    if (rc == 0)
        fuse_gen_bump(c->mount, ino);
    return rc;
}

int fuse_op_rename_in(fuse_ctx_t *c, uint32_t sdir, const char *sname,
                      uint32_t tdir, const char *tname, unsigned int flags)
{
    uint32_t sino, tino;
    int rc = filsys_walk(c->fs, sdir, sname, &sino);
    if (rc)
        return rc;
    int replaces = filsys_walk(c->fs, tdir, tname, &tino) == 0 && tino != sino;
    int defer = replaces && fuse_open_refs(c->mount, tino) > 0;
    int last = replaces && last_name(c, tino);
    rc = filsys_rename_in(c->fs, sdir, sname, tdir, tname, rename_flags(flags), defer);
    if (rc == 0 && last && !defer)
        fuse_gen_bump(c->mount, tino);
    return rc;
}
