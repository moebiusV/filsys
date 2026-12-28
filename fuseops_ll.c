/* fuseops_ll.c - the adapter for libfuse's low-level API: translate its
 * requests onto the FUSE-free fuse_core.c bodies.
 *
 * The path API (fuseops.c) gives every name its own kernel node, so the two
 * names of a hard link are two nodes: FreeBSD's fusefs refuses such a link
 * ("Server assigned wrong inode for a hard link"), and elsewhere a write
 * through one name leaves the other's cached size stale (F5 of
 * docs/comparison.md).  Here the kernel's node id is the inode number, so a
 * file has one node whatever its names, and neither can happen.
 *
 * Node ids.  The kernel's root is node 1 (libfuse's FUSE_ROOT_ID, which
 * OpenBSD keeps in a private header as FUSE_ROOT_INO); a filesystem's root
 * inode is not (V7's is 2).  The two numbers are swapped, every other node id
 * is its inode number: a bijection with no table.  An inode number freed and
 * handed out again is a new node by its generation (fuse_gen, fuse_core.c).
 *
 * macFUSE has the same API.  configure compiles this file there with
 * FUSE_DARWIN_ENABLE_EXTENSIONS=0, which makes macFUSE take the plain libfuse
 * types (struct stat, fuse_entry_param, statvfs) in place of its Darwin ones,
 * so nothing here is macOS's own.  It has been built against macFUSE but not
 * yet mounted on a Mac; --with-fuse-api=path keeps the older fuseops_macos.c.
 *
 * OpenBSD's libfuse has FUSE 2's form of the API (since 2026, OpenBSD 8.0):
 * a rename with no flags, no forget_multi, and a session made by
 * fuse_lowlevel_new on the channel fuse_mount returns.  Those three are the
 * only differences, each under FUSE_USE_VERSION < 30 (configure gives 26 for
 * FUSE 2, 35 for FUSE 3); --with-fuse-api=path keeps fuseops_openbsd.c.
 *
 * The loop runs single-threaded, as the path adapters do: the engine's
 * superblock is shared state.  The hard_remove open table of fuse_core.c is
 * used as by the path adapters: an inode unlinked while open is freed on its
 * last release.
 *
 * SPDX-License-Identifier: ISC */
#include <config.h>
#include "fuse_core.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <fuse_lowlevel.h>

/* The kernel's root node, in every libfuse. */
enum { ROOT_NODE = 1 };

/* What the kernel may keep, as the path API's defaults were. */
static const double ATTR_TIMEOUT = 1.0;
static const double ENTRY_TIMEOUT = 1.0;

static fuse_ctx_t ctx_of(fuse_req_t req)
{
    const struct fuse_ctx *rc = fuse_req_ctx(req);
    fuse_ctx_t c;
    c.mount = (fuse_mount_t *)fuse_req_userdata(req);
    c.fs = c.mount->fs;
    c.uid = rc->uid;
    c.gid = rc->gid;
    return c;
}

/* The swap of node 1 and the root inode (an involution: one function both
 * ways). */
static uint32_t swap_root(const fuse_ctx_t *c, uint64_t n)
{
    uint32_t root = filsys_rootino(c->fs);
    if (n == ROOT_NODE)
        return root;
    if (n == root)
        return ROOT_NODE;
    return (uint32_t)n;
}

static uint32_t ino_of(const fuse_ctx_t *c, fuse_ino_t node) { return swap_root(c, node); }
static fuse_ino_t node_of(const fuse_ctx_t *c, uint32_t ino) { return swap_root(c, ino); }

static void reply_entry(fuse_req_t req, const fuse_ctx_t *c, int rc,
                        const struct stat *st)
{
    if (rc) {
        fuse_reply_err(req, -rc);
        return;
    }
    struct fuse_entry_param e;
    memset(&e, 0, sizeof e);
    e.ino = node_of(c, (uint32_t)st->st_ino);
    e.generation = fuse_gen(c->mount, (uint32_t)st->st_ino);
    e.attr = *st;
    e.attr_timeout = ATTR_TIMEOUT;
    e.entry_timeout = ENTRY_TIMEOUT;
    fuse_reply_entry(req, &e);
}

static void reply_attr(fuse_req_t req, fuse_ctx_t *c, uint32_t ino)
{
    struct stat st;
    int rc = fuse_op_getattr_ino(c, ino, &st);
    if (rc)
        fuse_reply_err(req, -rc);
    else
        fuse_reply_attr(req, &st, ATTR_TIMEOUT);
}

/* ---- names ---------------------------------------------------------------- */

static void ll_lookup(fuse_req_t req, fuse_ino_t parent, const char *name)
{
    fuse_ctx_t c = ctx_of(req);
    struct stat st;
    reply_entry(req, &c, fuse_op_lookup(&c, ino_of(&c, parent), name, &st), &st);
}

/* A node id is an inode number, so nothing is held and forget only replies.
 * The count is uint64_t in FUSE 3 and unsigned long in FUSE 2: the same type
 * on LP64 Linux, two types on macOS and on 32-bit hosts.  ll_ops takes the one
 * the header declares. */
static void ll_forget_u64(fuse_req_t req, fuse_ino_t ino, uint64_t nlookup)
{
    (void)ino; (void)nlookup;
    fuse_reply_none(req);
}

static void ll_forget_ulong(fuse_req_t req, fuse_ino_t ino,
                            unsigned long nlookup)
{
    (void)ino; (void)nlookup;
    fuse_reply_none(req);
}

#if FUSE_USE_VERSION >= 30   /* FUSE 2 has no forget_multi */
static void ll_forget_multi(fuse_req_t req, size_t count,
                            struct fuse_forget_data *forgets)
{
    (void)count; (void)forgets;
    fuse_reply_none(req);
}
#endif

static void ll_mknod(fuse_req_t req, fuse_ino_t parent, const char *name,
                     mode_t mode, dev_t rdev)
{
    fuse_ctx_t c = ctx_of(req);
    struct stat st;
    reply_entry(req, &c, fuse_op_mknod_in(&c, ino_of(&c, parent), name, mode, rdev, &st), &st);
}

static void ll_mkdir(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode)
{
    fuse_ctx_t c = ctx_of(req);
    struct stat st;
    reply_entry(req, &c, fuse_op_mkdir_in(&c, ino_of(&c, parent), name, mode, &st), &st);
}

static void ll_symlink(fuse_req_t req, const char *target, fuse_ino_t parent,
                       const char *name)
{
    fuse_ctx_t c = ctx_of(req);
    struct stat st;
    reply_entry(req, &c, fuse_op_symlink_in(&c, target, ino_of(&c, parent), name, &st), &st);
}

static void ll_link(fuse_req_t req, fuse_ino_t ino, fuse_ino_t newparent,
                    const char *newname)
{
    fuse_ctx_t c = ctx_of(req);
    struct stat st;
    reply_entry(req, &c, fuse_op_link_in(&c, ino_of(&c, ino), ino_of(&c, newparent),
                                         newname, &st), &st);
}

static void ll_unlink(fuse_req_t req, fuse_ino_t parent, const char *name)
{
    fuse_ctx_t c = ctx_of(req);
    fuse_reply_err(req, -fuse_op_unlink_in(&c, ino_of(&c, parent), name));
}

static void ll_rmdir(fuse_req_t req, fuse_ino_t parent, const char *name)
{
    fuse_ctx_t c = ctx_of(req);
    fuse_reply_err(req, -fuse_op_rmdir_in(&c, ino_of(&c, parent), name));
}

static void rename_in(fuse_req_t req, fuse_ino_t parent, const char *name,
                      fuse_ino_t newparent, const char *newname, unsigned int flags)
{
    fuse_ctx_t c = ctx_of(req);
    fuse_reply_err(req, -fuse_op_rename_in(&c, ino_of(&c, parent), name,
                                           ino_of(&c, newparent), newname, flags));
}

#if FUSE_USE_VERSION >= 30
static void ll_rename(fuse_req_t req, fuse_ino_t parent, const char *name,
                      fuse_ino_t newparent, const char *newname, unsigned int flags)
{
    rename_in(req, parent, name, newparent, newname, flags);
}
#else                        /* FUSE 2: a rename has no flags */
static void ll_rename(fuse_req_t req, fuse_ino_t parent, const char *name,
                      fuse_ino_t newparent, const char *newname)
{
    rename_in(req, parent, name, newparent, newname, 0);
}
#endif

/* ---- attributes ----------------------------------------------------------- */

static void ll_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    (void)fi;
    fuse_ctx_t c = ctx_of(req);
    reply_attr(req, &c, ino_of(&c, ino));
}

/* One request may set several things; they are made in turn, and the first
 * refusal is the answer (what was already made stays, as with the path API's
 * separate chmod, chown, truncate and utimens). */
static void ll_setattr(fuse_req_t req, fuse_ino_t node, struct stat *attr,
                       int to_set, struct fuse_file_info *fi)
{
    (void)fi;   /* the node is the inode, open or unlinked alike */
    fuse_ctx_t c = ctx_of(req);
    uint32_t ino = ino_of(&c, node);
    int rc = 0;
    if (to_set & FUSE_SET_ATTR_MODE)
        rc = fuse_op_chmod_ino(&c, ino, attr->st_mode);
    if (!rc && (to_set & (FUSE_SET_ATTR_UID | FUSE_SET_ATTR_GID)))
        rc = fuse_op_chown_ino(&c, ino,
                               to_set & FUSE_SET_ATTR_UID ? attr->st_uid : (uid_t)-1,
                               to_set & FUSE_SET_ATTR_GID ? attr->st_gid : (gid_t)-1);
    if (!rc && (to_set & FUSE_SET_ATTR_SIZE))
        rc = fuse_op_truncate_ino(&c, ino, attr->st_size);
    if (!rc && (to_set & (FUSE_SET_ATTR_ATIME | FUSE_SET_ATTR_MTIME |
                          FUSE_SET_ATTR_ATIME_NOW | FUSE_SET_ATTR_MTIME_NOW))) {
        /* the seconds through st_atime and st_mtime, which name them on
         * every system; the nanoseconds as this one names them */
        struct timespec tv[2];
        long ans = 0, mns = 0;
#ifdef HAVE_STRUCT_STAT_ST_ATIM
        ans = attr->st_atim.tv_nsec;
        mns = attr->st_mtim.tv_nsec;
#elif defined(HAVE_STRUCT_STAT_ST_ATIMESPEC)
        ans = attr->st_atimespec.tv_nsec;
        mns = attr->st_mtimespec.tv_nsec;
#endif
        tv[0].tv_sec = to_set & FUSE_SET_ATTR_ATIME ? attr->st_atime : 0;
        tv[1].tv_sec = to_set & FUSE_SET_ATTR_MTIME ? attr->st_mtime : 0;
        tv[0].tv_nsec = to_set & FUSE_SET_ATTR_ATIME_NOW ? UTIME_NOW
                      : to_set & FUSE_SET_ATTR_ATIME ? ans : UTIME_OMIT;
        tv[1].tv_nsec = to_set & FUSE_SET_ATTR_MTIME_NOW ? UTIME_NOW
                      : to_set & FUSE_SET_ATTR_MTIME ? mns : UTIME_OMIT;
        rc = fuse_op_utimens_ino(&c, ino, tv);
    }
    if (rc)
        fuse_reply_err(req, -rc);
    else
        reply_attr(req, &c, ino);
}

static void ll_readlink(fuse_req_t req, fuse_ino_t ino)
{
    fuse_ctx_t c = ctx_of(req);
    char *buf = malloc(PATH_MAX + 1);
    int rc = buf ? fuse_op_readlink_ino(&c, ino_of(&c, ino), buf, PATH_MAX + 1) : -ENOMEM;
    if (rc)
        fuse_reply_err(req, -rc);
    else
        fuse_reply_readlink(req, buf);
    free(buf);
}

static void ll_access(fuse_req_t req, fuse_ino_t ino, int mask)
{
    fuse_ctx_t c = ctx_of(req);
    fuse_reply_err(req, -fuse_op_access_ino(&c, ino_of(&c, ino), mask));
}

static void ll_statfs(fuse_req_t req, fuse_ino_t ino)
{
    (void)ino;
    fuse_ctx_t c = ctx_of(req);
    struct statvfs st;
    int rc = fuse_op_statfs(&c, &st);
    if (rc)
        fuse_reply_err(req, -rc);
    else
        fuse_reply_statfs(req, &st);
}

/* ---- files ---------------------------------------------------------------- */

static void ll_open(fuse_req_t req, fuse_ino_t node, struct fuse_file_info *fi)
{
    fuse_ctx_t c = ctx_of(req);
    uint32_t ino = ino_of(&c, node);
    int rc = fuse_op_open_ino(&c, ino, fi->flags);
    if (rc) {
        fuse_reply_err(req, -rc);
        return;
    }
    fi->fh = ino;
    if (fuse_reply_open(req, fi) != 0)   /* the open was interrupted */
        fuse_open_release(c.mount, ino);
}

static void ll_create(fuse_req_t req, fuse_ino_t parent, const char *name,
                      mode_t mode, struct fuse_file_info *fi)
{
    fuse_ctx_t c = ctx_of(req);
    struct stat st;
    int rc = fuse_op_create_in(&c, ino_of(&c, parent), name, mode, &st);
    if (rc) {
        fuse_reply_err(req, -rc);
        return;
    }
    struct fuse_entry_param e;
    memset(&e, 0, sizeof e);
    e.ino = node_of(&c, (uint32_t)st.st_ino);
    e.generation = fuse_gen(c.mount, (uint32_t)st.st_ino);
    e.attr = st;
    e.attr_timeout = ATTR_TIMEOUT;
    e.entry_timeout = ENTRY_TIMEOUT;
    fi->fh = (uint32_t)st.st_ino;
    if (fuse_reply_create(req, &e, fi) != 0)
        fuse_open_release(c.mount, (uint32_t)st.st_ino);
}

static void ll_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
                    struct fuse_file_info *fi)
{
    (void)fi;
    fuse_ctx_t c = ctx_of(req);
    char *buf = malloc(size ? size : 1);
    if (!buf) {
        fuse_reply_err(req, ENOMEM);
        return;
    }
    int n = fuse_op_read(&c, ino_of(&c, ino), buf, size, off);
    if (n < 0)
        fuse_reply_err(req, -n);
    else
        fuse_reply_buf(req, buf, (size_t)n);
    free(buf);
}

static void ll_write(fuse_req_t req, fuse_ino_t ino, const char *buf, size_t size,
                     off_t off, struct fuse_file_info *fi)
{
    (void)fi;
    fuse_ctx_t c = ctx_of(req);
    int n = fuse_op_write(&c, ino_of(&c, ino), buf, size, off);
    if (n < 0)
        fuse_reply_err(req, -n);
    else
        fuse_reply_write(req, (size_t)n);
}

static void ll_flush(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    (void)ino; (void)fi;
    fuse_ctx_t c = ctx_of(req);
    fuse_reply_err(req, -fuse_op_flush(&c));
}

static void ll_fsync(fuse_req_t req, fuse_ino_t ino, int datasync,
                     struct fuse_file_info *fi)
{
    (void)ino; (void)datasync; (void)fi;
    fuse_ctx_t c = ctx_of(req);
    fuse_reply_err(req, -fuse_op_fsync(&c));
}

static void ll_release(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    (void)ino;
    fuse_ctx_t c = ctx_of(req);
    fuse_reply_err(req, -fuse_op_release(&c, fi->fh));
}

/* ---- directories ---------------------------------------------------------- */

static void ll_opendir(fuse_req_t req, fuse_ino_t node, struct fuse_file_info *fi)
{
    fuse_ctx_t c = ctx_of(req);
    filsys_inode_t ip;
    int rc = filsys_read_inode(c.fs, ino_of(&c, node), &ip);
    if (!rc && !filsys_is_dir(c.fs, &ip))
        rc = -ENOTDIR;
    if (rc)
        fuse_reply_err(req, -rc);
    else
        fuse_reply_open(req, fi);
}

struct rd_buf {
    fuse_req_t req;
    char      *buf;
    size_t     size, used;
};

/* One entry into the reply; one that does not fit stops the walk, and the
 * next readdir resumes at the last entry's offset, so nothing is lost. */
static int rd_emit(void *arg, const char *name, const struct stat *st, uint64_t off)
{
    struct rd_buf *b = arg;
    size_t n = fuse_add_direntry(b->req, b->buf + b->used, b->size - b->used,
                                 name, st, (off_t)off);
    if (n > b->size - b->used)
        return 1;
    b->used += n;
    return 0;
}

static void ll_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
                       struct fuse_file_info *fi)
{
    (void)fi;
    fuse_ctx_t c = ctx_of(req);
    struct rd_buf b = { req, malloc(size ? size : 1), size, 0 };
    if (!b.buf) {
        fuse_reply_err(req, ENOMEM);
        return;
    }
    int rc = fuse_op_readdir_ino(&c, ino_of(&c, ino), off < 0 ? 0 : (uint64_t)off,
                                 rd_emit, &b);
    if (rc)
        fuse_reply_err(req, -rc);
    else
        fuse_reply_buf(req, b.buf, b.used);
    free(b.buf);
}

static void ll_releasedir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    (void)ino; (void)fi;
    fuse_reply_err(req, 0);
}

static void ll_fsyncdir(fuse_req_t req, fuse_ino_t ino, int datasync,
                        struct fuse_file_info *fi)
{
    (void)ino; (void)datasync; (void)fi;
    fuse_ctx_t c = ctx_of(req);
    fuse_reply_err(req, -fuse_op_fsync(&c));
}

/* ---- the session ---------------------------------------------------------- */

static void ll_destroy(void *userdata)
{
    fuse_mount_t *m = userdata;
    fuse_open_drain(m);   /* free unlinked-but-open inodes */
    filsys_sync(m->fs);   /* flush on unmount; main() closes */
}

static const struct fuse_lowlevel_ops ll_ops = {
    .destroy      = ll_destroy,
    .lookup       = ll_lookup,
    .forget       = _Generic(((struct fuse_lowlevel_ops *)0)->forget,
                             void (*)(fuse_req_t, fuse_ino_t, unsigned long):
                                 ll_forget_ulong,
                             default: ll_forget_u64),
#if FUSE_USE_VERSION >= 30
    .forget_multi = ll_forget_multi,
#endif
    .getattr      = ll_getattr,
    .setattr      = ll_setattr,
    .readlink     = ll_readlink,
    .mknod        = ll_mknod,
    .mkdir        = ll_mkdir,
    .unlink       = ll_unlink,
    .rmdir        = ll_rmdir,
    .symlink      = ll_symlink,
    .rename       = ll_rename,
    .link         = ll_link,
    .open         = ll_open,
    .read         = ll_read,
    .write        = ll_write,
    .flush        = ll_flush,
    .release      = ll_release,
    .fsync        = ll_fsync,
    .opendir      = ll_opendir,
    .readdir      = ll_readdir,
    .releasedir   = ll_releasedir,
    .fsyncdir     = ll_fsyncdir,
    .statfs       = ll_statfs,
    .access       = ll_access,
    .create       = ll_create,
};

/* As fuse_main does for the path adapters: the -o options (ro, allow_other,
 * default_permissions, ...) and -d go to the session, which mounts; then the
 * daemon detaches unless -f or -d, and serves until unmounted or signalled. */
#if FUSE_USE_VERSION >= 30
int fuse_run(fuse_ctx_t *ctx, const fuse_mount_opts_t *opts)
{
    struct fuse_args args = FUSE_ARGS_INIT(0, NULL);
    int rc = 1;
    if (fuse_opt_add_arg(&args, opts->argv0) ||
        (opts->debug && fuse_opt_add_arg(&args, "-d")) ||
        (opts->fuse_opts && opts->fuse_opts[0] &&
         (fuse_opt_add_arg(&args, "-o") || fuse_opt_add_arg(&args, opts->fuse_opts))))
        goto out;
    struct fuse_session *se = fuse_session_new(&args, &ll_ops, sizeof ll_ops, ctx->mount);
    if (!se)
        goto out;
    if (fuse_set_signal_handlers(se) == 0) {
        if (fuse_session_mount(se, opts->mountpoint) == 0) {
            if (fuse_daemonize(opts->foreground || opts->debug) == 0)
                rc = fuse_session_loop(se) == 0 ? 0 : 1;
            fuse_session_unmount(se);
        }
        fuse_remove_signal_handlers(se);
    }
    fuse_session_destroy(se);
out:
    fuse_opt_free_args(&args);
    return rc;
}
#else
/* FUSE 2: fuse_mount takes the mount options (ro, allow_other,
 * default_permissions) and gives a channel; fuse_lowlevel_new takes only the
 * session's own (-d), refusing any other, so each gets its own list.  The
 * order is libfuse 2's (its hello_ll example), which OpenBSD's follows. */
int fuse_run(fuse_ctx_t *ctx, const fuse_mount_opts_t *opts)
{
    struct fuse_args margs = FUSE_ARGS_INIT(0, NULL);
    struct fuse_args sargs = FUSE_ARGS_INIT(0, NULL);
    int rc = 1;
    if (fuse_opt_add_arg(&margs, opts->argv0) ||
        (opts->fuse_opts && opts->fuse_opts[0] &&
         (fuse_opt_add_arg(&margs, "-o") || fuse_opt_add_arg(&margs, opts->fuse_opts))) ||
        fuse_opt_add_arg(&sargs, opts->argv0) ||
        (opts->debug && fuse_opt_add_arg(&sargs, "-d")))
        goto out;
    struct fuse_chan *ch = fuse_mount(opts->mountpoint, &margs);
    if (!ch)
        goto out;
    struct fuse_session *se = fuse_lowlevel_new(&sargs, &ll_ops, sizeof ll_ops, ctx->mount);
    if (se) {
        if (fuse_set_signal_handlers(se) != -1) {
            fuse_session_add_chan(se, ch);
            if (fuse_daemonize(opts->foreground || opts->debug) == 0)
                rc = fuse_session_loop(se) == 0 ? 0 : 1;
            fuse_remove_signal_handlers(se);
            fuse_session_remove_chan(ch);
        }
        fuse_session_destroy(se);
    }
    fuse_unmount(opts->mountpoint, ch);
out:
    fuse_opt_free_args(&margs);
    fuse_opt_free_args(&sargs);
    return rc;
}
#endif
