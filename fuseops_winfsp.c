/* fuseops_winfsp.c - the adapter for native Windows, on WinFsp's FUSE 2 API.
 *
 * WinFsp (https://winfsp.dev) has FUSE's operations with types of its own
 * (struct fuse_stat, fuse_off_t, ...), so the trampolines of fuseops_common.c
 * do not fit and this adapter has all of its own, onto the same fuse_core.c
 * bodies.
 *
 * Files made through the mount are owned by 0 (root) on the disk.  Unless the
 * disk's owners or a uid=/gid= were asked for, every file is shown as the
 * mounting user's (WinFsp's -o uid=-1,gid=-1).
 *
 * winfsp-*.dll is not on the DLL search path: it is delay-loaded, and loaded
 * from the directory WinFsp's installer records, before the first call.
 *
 * SPDX-License-Identifier: ISC */
#include <config.h>
#include "fuse_core.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

#include <fuse.h>

#if defined(__aarch64__)
static const char winfsp_dll[] = "bin\\winfsp-a64.dll";
#elif defined(__x86_64__)
static const char winfsp_dll[] = "bin\\winfsp-x64.dll";
#else
static const char winfsp_dll[] = "bin\\winfsp-x86.dll";
#endif

static int load_winfsp(void)
{
    char path[MAX_PATH + sizeof winfsp_dll + 1];
    DWORD size = MAX_PATH, type = 0;
    HKEY key;
    LONG rc = RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\WinFsp", 0,
                            KEY_QUERY_VALUE | KEY_WOW64_32KEY, &key);
    if (rc == ERROR_SUCCESS) {
        rc = RegQueryValueExA(key, "InstallDir", NULL, &type, (BYTE *)path, &size);
        RegCloseKey(key);
    }
    if (rc != ERROR_SUCCESS || type != REG_SZ || size == 0)
        return -1;
    path[size < MAX_PATH ? size : MAX_PATH] = 0;
    size_t n = strlen(path);
    if (n && path[n - 1] != '\\')
        path[n++] = '\\';
    memcpy(path + n, winfsp_dll, sizeof winfsp_dll);
    return LoadLibraryA(path) ? 0 : -1;
}

static fuse_ctx_t ctx_of_request(void)
{
    fuse_ctx_t c;
    c.mount = (fuse_mount_t *)fuse_get_context()->private_data;
    c.fs = c.mount->fs;
    c.uid = 0;
    c.gid = 0;
    return c;
}

/* An open file or directory is its inode number; 0 means none was stashed. */
static int win_getattr(const char *path, struct fuse_stat *st)
{
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_getattr(&c, path, st);
}

static int win_fgetattr(const char *path, struct fuse_stat *st,
                        struct fuse_file_info *fi)
{
    fuse_ctx_t c = ctx_of_request();
    if (fi && fi->fh)
        return fuse_op_getattr_ino(&c, fi->fh, st);
    return fuse_op_getattr(&c, path, st);
}

struct rd_bridge {
    void *buf;
    fuse_fill_dir_t filler;
    uint64_t off;   /* entries with next_off <= off were already sent */
};

static int rd_emit(void *arg, const char *name, const struct fuse_stat *st,
                   uint64_t off)
{
    struct rd_bridge *b = arg;
    if (off <= b->off)
        return 0;
    return b->filler(b->buf, name, st, (fuse_off_t)off);
}

static int win_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                       fuse_off_t off, struct fuse_file_info *fi)
{
    (void)fi;
    struct rd_bridge b = { buf, filler, off < 0 ? 0 : (uint64_t)off };
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_readdir(&c, path, rd_emit, &b);
}

static int win_open(const char *path, struct fuse_file_info *fi)
{
    fuse_ctx_t c = ctx_of_request();
    uint64_t fh = 0;
    int rc = fuse_op_open(&c, path, fi->flags, &fh);
    if (rc == 0)
        fi->fh = fh;
    return rc;
}

static int win_create(const char *path, fuse_mode_t mode, struct fuse_file_info *fi)
{
    fuse_ctx_t c = ctx_of_request();
    uint64_t fh = 0;
    int rc = fuse_op_create(&c, path, (mode_t)mode, &fh);
    if (rc == 0)
        fi->fh = fh;
    return rc;
}

static int win_read(const char *path, char *buf, size_t size, fuse_off_t off,
                    struct fuse_file_info *fi)
{
    (void)path;
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_read(&c, fi->fh, buf, size, off);
}

static int win_write(const char *path, const char *buf, size_t size,
                     fuse_off_t off, struct fuse_file_info *fi)
{
    (void)path;
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_write(&c, fi->fh, buf, size, off);
}

static int win_flush(const char *path, struct fuse_file_info *fi)
{
    (void)path; (void)fi;
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_flush(&c);
}

static int win_fsync(const char *path, int datasync, struct fuse_file_info *fi)
{
    (void)path; (void)datasync; (void)fi;
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_fsync(&c);
}

static int win_release(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_release(&c, fi->fh);
}

static int win_readlink(const char *path, char *buf, size_t size)
{
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_readlink(&c, path, buf, size);
}

static int win_mkdir(const char *path, fuse_mode_t mode)
{
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_mkdir(&c, path, (mode_t)mode);
}

static int win_mknod(const char *path, fuse_mode_t mode, fuse_dev_t dev)
{
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_mknod(&c, path, (mode_t)mode, dev);
}

static int win_symlink(const char *target, const char *linkpath)
{
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_symlink(&c, target, linkpath);
}

static int win_unlink(const char *path)
{
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_unlink(&c, path);
}

static int win_rmdir(const char *path)
{
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_rmdir(&c, path);
}

static int win_rename(const char *from, const char *to)
{
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_rename(&c, from, to, 0);
}

static int win_chmod(const char *path, fuse_mode_t mode)
{
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_chmod(&c, path, (mode_t)mode);
}

/* Accepted, and nothing recorded.  The numbers are WinFsp's for Windows
 * accounts, which mean nothing on these disks and need not fit them; and
 * WinFsp calls this on every create by an elevated user, to give the new file
 * to Administrators (544). */
static int win_chown(const char *path, fuse_uid_t uid, fuse_gid_t gid)
{
    (void)path; (void)uid; (void)gid;
    fuse_ctx_t c = ctx_of_request();
    return filsys_is_readonly(c.fs) ? -EROFS : 0;
}

static int win_truncate(const char *path, fuse_off_t size)
{
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_truncate(&c, path, size);
}

static int win_ftruncate(const char *path, fuse_off_t size, struct fuse_file_info *fi)
{
    fuse_ctx_t c = ctx_of_request();
    if (fi && fi->fh)
        return fuse_op_truncate_ino(&c, fi->fh, size);
    return fuse_op_truncate(&c, path, size);
}

static int win_utimens(const char *path, const struct fuse_timespec tv[2])
{
    fuse_ctx_t c = ctx_of_request();
    struct timespec t[2];
    for (int i = 0; tv && i < 2; i++) {
        t[i].tv_sec = tv[i].tv_sec;
        t[i].tv_nsec = (long)tv[i].tv_nsec;
    }
    return fuse_op_utimens(&c, path, tv ? t : NULL);
}

static int win_statfs(const char *path, struct fuse_statvfs *st)
{
    (void)path;
    fuse_ctx_t c = ctx_of_request();
    return fuse_op_statfs(&c, st);
}

static void *win_init(struct fuse_conn_info *conn)
{
    (void)conn;
    return fuse_get_context()->private_data;
}

static void win_destroy(void *private_data)
{
    fuse_mount_t *m = private_data;
    fuse_open_drain(m);            /* free unlinked-but-open inodes */
    filsys_sync(m->fs);            /* flush on unmount; main() closes */
}

static const struct fuse_operations fuse_ops = {
    .getattr   = win_getattr,
    .fgetattr  = win_fgetattr,
    .readdir   = win_readdir,
    .open      = win_open,
    .create    = win_create,
    .read      = win_read,
    .write     = win_write,
    .flush     = win_flush,
    .fsync     = win_fsync,
    .release   = win_release,
    .readlink  = win_readlink,
    .mkdir     = win_mkdir,
    .mknod     = win_mknod,
    .symlink   = win_symlink,
    .unlink    = win_unlink,
    .rmdir     = win_rmdir,
    .rename    = win_rename,
    .chmod     = win_chmod,
    .chown     = win_chown,
    .truncate  = win_truncate,
    .ftruncate = win_ftruncate,
    .utimens   = win_utimens,
    .statfs    = win_statfs,
    .init      = win_init,
    .destroy   = win_destroy,
};

int fuse_run(fuse_ctx_t *ctx, const fuse_mount_opts_t *opts)
{
    if (load_winfsp()) {
        fprintf(stderr, "%s: WinFsp is not installed (https://winfsp.dev)\n",
                opts->argv0);
        return 1;
    }

    struct fuse_args args = FUSE_ARGS_INIT(0, NULL);
    fuse_opt_add_arg(&args, opts->argv0);
    fuse_opt_add_arg(&args, "-s");   /* one thread: the superblock is shared */
    fuse_opt_add_arg(&args, "-f");
    if (opts->debug)
        fuse_opt_add_arg(&args, "-d");
    fuse_opt_add_arg(&args, "-o");
    fuse_opt_add_arg(&args, "use_ino");
    if (opts->own_files) {
        fuse_opt_add_arg(&args, "-o");
        fuse_opt_add_arg(&args, "uid=-1,gid=-1");
    }
    if (opts->fuse_opts && opts->fuse_opts[0]) {
        fuse_opt_add_arg(&args, "-o");
        fuse_opt_add_arg(&args, opts->fuse_opts);
    }
    fuse_opt_add_arg(&args, opts->mountpoint);
    int rc = fuse_main(args.argc, args.argv, &fuse_ops, ctx->mount);
    fuse_opt_free_args(&args);
    return rc;
}
