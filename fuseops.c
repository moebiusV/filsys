/* fuseops.c - the FUSE3 adapter: translate FUSE3 callbacks onto the FUSE-free
 * fuse_core.c bodies.
 *
 * The invariant trampolines live in fuseops_common.c; this file holds only the
 * callbacks whose FUSE3 signature differs from FUSE2/macFUSE (getattr, readdir,
 * rename, chmod, chown, truncate, utimens, statfs, init) plus the ops table and
 * fuse_run.
 *
 * SPDX-License-Identifier: ISC */
#include <config.h>
#include "fuse_core.h"
#include "fuseops_common.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <fuse.h>

/* ---- other names of a changed file ------------------------------------------
 *
 * The path API gives every name its own kernel node, so after a write, a link
 * or a chmod through one name of a file another name keeps its cached size,
 * link count and mode for attr_timeout, and a read through it stops at the old
 * size (F5 of docs/comparison.md).  Turning the cache off is no cure:
 * fstat of an unlinked open file then reaches libfuse with neither a path nor a
 * handle and fails ESTALE.  So the names of every file with more than one link
 * are remembered as getattr sees them, and when such a file changes they are
 * invalidated.  fuse_invalidate_path is sent from a thread of its own: from a
 * request handler on the single-threaded loop it could wait on a page the
 * kernel holds for a request that loop has not served yet. */

enum { ALIAS_MAX = 1024 };

static struct { uint32_t ino; char *path; } aliases[ALIAS_MAX];
static char *inval_q[ALIAS_MAX];
static int inval_n;
static int inval_stop;
static struct fuse *inval_fuse;
static pthread_t inval_thread;
static int inval_running;
static pthread_mutex_t alias_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t inval_cv = PTHREAD_COND_INITIALIZER;

static void *inval_main(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&alias_mu);
    for (;;) {
        while (!inval_n && !inval_stop)
            pthread_cond_wait(&inval_cv, &alias_mu);
        if (!inval_n && inval_stop)
            break;
        char *path = inval_q[--inval_n];
        pthread_mutex_unlock(&alias_mu);
        fuse_invalidate_path(inval_fuse, path);   /* -ENOENT if never looked up */
        free(path);
        pthread_mutex_lock(&alias_mu);
    }
    pthread_mutex_unlock(&alias_mu);
    return NULL;
}

/* Remember that `path` names inode `ino` (a file with more than one link). */
static void alias_note(uint32_t ino, const char *path)
{
    int fre = -1;
    pthread_mutex_lock(&alias_mu);
    for (int i = 0; i < ALIAS_MAX; i++) {
        if (aliases[i].path && aliases[i].ino == ino && !strcmp(aliases[i].path, path)) {
            pthread_mutex_unlock(&alias_mu);
            return;
        }
        if (!aliases[i].path && fre < 0)
            fre = i;
    }
    if (fre < 0)
        fre = (int)(ino % ALIAS_MAX);   /* full: forget one; it costs only staleness */
    free(aliases[fre].path);
    aliases[fre].path = strdup(path);
    aliases[fre].ino = ino;
    pthread_mutex_unlock(&alias_mu);
}

/* Inode `ino` changed: queue every remembered name of it for invalidation. */
static void alias_changed(uint32_t ino)
{
    if (!ino)
        return;
    pthread_mutex_lock(&alias_mu);
    for (int i = 0; i < ALIAS_MAX && inval_running; i++)
        if (aliases[i].path && aliases[i].ino == ino && inval_n < ALIAS_MAX) {
            char *dup = strdup(aliases[i].path);
            if (dup)
                inval_q[inval_n++] = dup;
        }
    pthread_cond_signal(&inval_cv);
    pthread_mutex_unlock(&alias_mu);
}

/* `path` (or, with prefix, everything under it) no longer names what it did. */
static void alias_forget(const char *path, int prefix)
{
    size_t n = strlen(path);
    pthread_mutex_lock(&alias_mu);
    for (int i = 0; i < ALIAS_MAX; i++) {
        const char *a = aliases[i].path;
        if (a && (!strcmp(a, path) || (prefix && !strncmp(a, path, n) && a[n] == '/'))) {
            free(aliases[i].path);
            aliases[i].path = NULL;
        }
    }
    pthread_mutex_unlock(&alias_mu);
}

static uint32_t ino_of(fuse_ctx_t *c, const char *path)
{
    uint32_t ino = 0;
    if (path && filsys_lookup(c->fs, path, &ino, NULL))
        ino = 0;
    return ino;
}

static int fuse_getattr(const char *path, struct stat *st, struct fuse_file_info *fi)
{
    fuse_ctx_t c = fuse_ctx();
    if (fi && fi->fh)   /* open (possibly unlinked) fd: stat the inode, not the path */
        return fuse_op_getattr_ino(&c, fi->fh, st);
    int rc = fuse_op_getattr(&c, path, st);
    if (rc == 0 && path && st->st_nlink > 1 && !S_ISDIR(st->st_mode))
        alias_note((uint32_t)st->st_ino, path);
    return rc;
}

static int fuse3_write(const char *path, const char *buf, size_t size, off_t off,
                       struct fuse_file_info *fi)
{
    int rc = fuse_write(path, buf, size, off, fi);
    if (rc > 0)
        alias_changed((uint32_t)fi->fh);
    return rc;
}

static int fuse3_link(const char *from, const char *to)
{
    int rc = fuse_link(from, to);
    if (rc == 0) {
        fuse_ctx_t c = fuse_ctx();
        alias_changed(ino_of(&c, to));   /* every name's link count went up */
    }
    return rc;
}

static int fuse3_unlink(const char *path)
{
    fuse_ctx_t c = fuse_ctx();
    uint32_t ino = ino_of(&c, path);
    int rc = fuse_unlink(path);
    if (rc == 0) {
        alias_forget(path, 0);
        alias_changed(ino);              /* the other names' link count went down */
    }
    return rc;
}

struct rd_bridge {
    void *buf;
    fuse_fill_dir_t filler;
    uint64_t off;   /* resume offset: entries with next_off <= off were already sent */
};

static int rd_emit(void *arg, const char *name, const struct stat *st,
                   uint64_t off)
{
    struct rd_bridge *b = arg;
    if (off <= b->off)
        return 0;                       /* skip past the resume point */
    return b->filler(b->buf, name, st, (off_t)off, 0);
}

static int fuse_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                        off_t off, struct fuse_file_info *fi,
                        enum fuse_readdir_flags fl)
{
    (void)fi; (void)fl;
    /* macFUSE >= 5.3 calls readdir with non-zero offsets even for the first
     * (and only) pass, so the resume offset must be honoured rather than
     * assumed zero. */
    struct rd_bridge b = { buf, filler, off < 0 ? 0 : (uint64_t)off };
    fuse_ctx_t c = fuse_ctx();
    return fuse_op_readdir(&c, path, rd_emit, &b);
}

static int fuse_rename_inner(const char *from, const char *to, unsigned int flags);

static int fuse_rename(const char *from, const char *to, unsigned int flags)
{
    fuse_ctx_t c = fuse_ctx();
    uint32_t replaced = ino_of(&c, to);
    int rc = fuse_rename_inner(from, to, flags);
    if (rc == 0) {
        alias_forget(from, 1);
        alias_forget(to, 1);
        alias_changed(replaced);         /* a replaced file lost a link */
    }
    return rc;
}

static int fuse_rename_inner(const char *from, const char *to, unsigned int flags)
{
    fuse_ctx_t c = fuse_ctx();
    return fuse_op_rename(&c, from, to, flags);
}

static int fuse_chmod(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    fuse_ctx_t c = fuse_ctx();
    int rc = (fi && fi->fh) ? fuse_op_chmod_ino(&c, fi->fh, mode)
                            : fuse_op_chmod(&c, path, mode);
    if (rc == 0)
        alias_changed(fi && fi->fh ? (uint32_t)fi->fh : ino_of(&c, path));
    return rc;
}

static int fuse_chown(const char *path, uid_t uid, gid_t gid, struct fuse_file_info *fi)
{
    fuse_ctx_t c = fuse_ctx();
    int rc = (fi && fi->fh) ? fuse_op_chown_ino(&c, fi->fh, uid, gid)
                            : fuse_op_chown(&c, path, uid, gid);
    if (rc == 0)
        alias_changed(fi && fi->fh ? (uint32_t)fi->fh : ino_of(&c, path));
    return rc;
}

static int fuse_truncate(const char *path, off_t size, struct fuse_file_info *fi)
{
    fuse_ctx_t c = fuse_ctx();
    int rc = (fi && fi->fh) ? fuse_op_truncate_ino(&c, fi->fh, size)
                            : fuse_op_truncate(&c, path, size);
    if (rc == 0)
        alias_changed(fi && fi->fh ? (uint32_t)fi->fh : ino_of(&c, path));
    return rc;
}

static int fuse_utimens(const char *path, const struct timespec tv[2],
                        struct fuse_file_info *fi)
{
    fuse_ctx_t c = fuse_ctx();
    int rc = (fi && fi->fh) ? fuse_op_utimens_ino(&c, fi->fh, tv)
                            : fuse_op_utimens(&c, path, tv);
    if (rc == 0)
        alias_changed(fi && fi->fh ? (uint32_t)fi->fh : ino_of(&c, path));
    return rc;
}

static int fuse_statfs(const char *path, struct statvfs *st)
{
    (void)path;
    fuse_ctx_t c = fuse_ctx();
    return fuse_op_statfs(&c, st);
}

static void *fuse_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    (void)conn;
    cfg->kernel_cache = 0;   /* backing store is a plain file; don't cache pages */
    cfg->use_ino = 1;        /* stable inode numbers are reported (see fill_stat) */
    cfg->hard_remove = 1;    /* forced, not chosen; see fuseops_common.h */
    inval_fuse = fuse_get_context()->fuse;
    inval_stop = 0;
    inval_running = pthread_create(&inval_thread, NULL, inval_main, NULL) == 0;
    /* Return the handle we were given; private_data in later callbacks comes
     * from this, and fuse_get_context()->private_data already holds it. */
    return fuse_get_context()->private_data;
}

static void fuse3_destroy(void *private_data)
{
    if (inval_running) {
        pthread_mutex_lock(&alias_mu);
        inval_stop = 1;
        inval_running = 0;
        pthread_cond_signal(&inval_cv);
        pthread_mutex_unlock(&alias_mu);
        pthread_join(inval_thread, NULL);
    }
    for (int i = 0; i < ALIAS_MAX; i++) {
        free(aliases[i].path);
        aliases[i].path = NULL;
    }
    fuse_op_destroy(private_data);
}

static struct fuse_operations fuse_ops = {
    .getattr  = fuse_getattr,
    .readdir  = fuse_readdir,
    .open     = fuse_open,
    .read     = fuse_read,
    .write    = fuse3_write,
    .readlink = fuse_readlink,
    .create   = fuse_create,
    .link     = fuse3_link,
    .symlink  = fuse_symlink,
    .mkdir    = fuse_mkdir,
    .mknod    = fuse_mknod,
    .unlink   = fuse3_unlink,
    .rmdir    = fuse_rmdir,
    .rename   = fuse_rename,
    .chmod    = fuse_chmod,
    .chown    = fuse_chown,
    .truncate = fuse_truncate,
    .utimens  = fuse_utimens,
    .statfs   = fuse_statfs,
    .access   = fuse_access,
    .flush    = fuse_flush,
    .fsync    = fuse_fsync,
    .release  = fuse_release,
    .init     = fuse_init,
    .destroy  = fuse3_destroy,
};

static const fuse_quirks_t fuse_quirks = { .use_ino_mount_opt = 0 };

int fuse_run(fuse_ctx_t *ctx, const fuse_mount_opts_t *opts)
{
    return fuse_run_common(ctx, opts, &fuse_ops, &fuse_quirks);
}
