/* filsys_path.c - the userspace path-taking API.
 *
 * The engine core (filsys.c) is node-anchored: it exposes filsys_walk and the
 * _in / _ino primitives and never sees a path string.  This file is the
 * userspace shell over them: it splits a path, walks it one component at a
 * time via filsys_walk, and delegates each operation to the matching
 * node-anchored primitive.  It is not compiled into a kernel; only the FUSE
 * frontend and the tools link it.
 *
 * SPDX-License-Identifier: ISC
 */
#include <config.h>
#include "filsys.h"

#include <errno.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>

/* Split `path` into a parent directory, the first *dlen bytes of it, and a
 * final name (which need only hold up to 63 bytes + NUL). */
static int split_path(const char *path, size_t *dlen, char *name, size_t namesz) {
    if (!path)
        return -ESTALE;
    const char *slash = strrchr(path, '/');
    if (!slash)
        return -EINVAL;
    *dlen = (size_t)(slash - path);
    if (*dlen == 0)
        *dlen = 1;
    if (*dlen >= PATH_MAX)
        return -ENAMETOOLONG;
    const char *nm = slash + 1;
    if (!*nm)
        return -EINVAL;
    size_t nlen = strlen(nm);
    if (nlen >= namesz)
        return -ENAMETOOLONG;
    memcpy(name, nm, nlen + 1);
    return 0;
}

/* Resolve the first `n` bytes of a path to an inode, walking one component at a
 * time from the root via filsys_walk. */
static int walk_path(filsys_t *fs, const char *path, size_t n, uint32_t *ino,
                     filsys_inode_t *ip) {
    if (path[0] != '/')
        return -EINVAL;
    uint32_t cur = filsys_rootino(fs);
    const char *p = path + 1, *end = path + n;
    while (p < end) {
        const char *slash = memchr(p, '/', (size_t)(end - p));
        size_t len = (size_t)((slash ? slash : end) - p);
        if (len == 0) {
            p++;
            continue;
        }
        char name[FILSYS_NAMEBUF];
        if (len >= sizeof(name))
            return -ENAMETOOLONG;
        memcpy(name, p, len);
        name[len] = 0;
        int rc = filsys_walk(fs, cur, name, &cur);
        if (rc)
            return rc;
        p += len + (slash != NULL);
    }
    *ino = cur;
    if (ip)
        return filsys_read_inode(fs, cur, ip);
    return 0;
}

/* Resolve a full path to an inode. */
static int path_lookup(filsys_t *fs, const char *path, uint32_t *ino,
                       filsys_inode_t *ip) {
    /* NULL: a FUSE request for a file that has no name any more (nullpath_ok);
     * only an open handle can reach it */
    if (!path)
        return -ESTALE;
    return walk_path(fs, path, strlen(path), ino, ip);
}

/* Split `path` into a parent directory and a final name, then resolve the
 * parent.  On success `dino` holds the parent and `name` the basename. */
static int resolve_parent(filsys_t *fs, const char *path, uint32_t *dino, char *name) {
    size_t dlen;
    int rc = split_path(path, &dlen, name, filsys_namemax(fs) + 1);
    if (rc)
        return rc;
    return walk_path(fs, path, dlen, dino, NULL);
}

int filsys_lookup(filsys_t *fs, const char *path, uint32_t *ino, filsys_inode_t *ip) {
    return path_lookup(fs, path, ino, ip);
}

ssize_t filsys_read(filsys_t *fs, const char *path, void *buf, size_t size, off_t off) {
    uint32_t ino;
    int rc = path_lookup(fs, path, &ino, NULL);
    if (rc)
        return rc;
    return filsys_read_ino(fs, ino, buf, size, off);
}

ssize_t filsys_write(filsys_t *fs, const char *path, const void *buf, size_t size, off_t off) {
    uint32_t ino;
    int rc = path_lookup(fs, path, &ino, NULL);
    if (rc)
        return rc;
    return filsys_write_ino(fs, ino, buf, size, off);
}

int filsys_create(filsys_t *fs, const char *path, mode_t mode, uid_t uid, gid_t gid,
                  uint32_t *ino) {
    char name[FILSYS_NAMEBUF];
    uint32_t dino;
    int rc = resolve_parent(fs, path, &dino, name);
    if (rc)
        return rc;
    return filsys_create_in(fs, dino, name, mode, uid, gid, ino);
}

int filsys_mkdir(filsys_t *fs, const char *path, mode_t mode, uid_t uid, gid_t gid) {
    char name[FILSYS_NAMEBUF];
    uint32_t dino;
    int rc = resolve_parent(fs, path, &dino, name);
    if (rc)
        return rc;
    return filsys_mkdir_in(fs, dino, name, mode, uid, gid);
}

int filsys_mknod(filsys_t *fs, const char *path, mode_t mode, uint64_t rdev,
                 uid_t uid, gid_t gid) {
    if ((mode & S_IFMT) == S_IFREG)
        return filsys_create(fs, path, mode & 07777, uid, gid, NULL);
    char name[FILSYS_NAMEBUF];
    uint32_t dino;
    int rc = resolve_parent(fs, path, &dino, name);
    if (rc)
        return rc;
    return filsys_mknod_in(fs, dino, name, mode, rdev, uid, gid);
}

int filsys_unlink(filsys_t *fs, const char *path, int defer) {
    char name[FILSYS_NAMEBUF];
    size_t dlen;
    int rc = split_path(path, &dlen, name, filsys_namemax(fs) + 1);
    if (rc)
        return rc;
    filsys_inode_t ip;
    uint32_t ino;
    rc = path_lookup(fs, path, &ino, &ip);
    if (rc)
        return rc;
    if (filsys_is_dir(fs, &ip))
        return -EISDIR;
    uint32_t dino;
    rc = walk_path(fs, path, dlen, &dino, NULL);
    if (rc)
        return rc;
    return filsys_unlink_in(fs, dino, name, defer);
}

int filsys_rmdir(filsys_t *fs, const char *path) {
    char name[FILSYS_NAMEBUF];
    uint32_t dino;
    int rc = resolve_parent(fs, path, &dino, name);
    if (rc)
        return rc;
    return filsys_rmdir_in(fs, dino, name);
}

int filsys_link(filsys_t *fs, const char *from, const char *to) {
    uint32_t ino;
    int rc = path_lookup(fs, from, &ino, NULL);
    if (rc)
        return rc;
    char name[FILSYS_NAMEBUF];
    uint32_t dino;
    rc = resolve_parent(fs, to, &dino, name);
    if (rc)
        return rc;
    return filsys_link_in(fs, ino, dino, name);
}

int filsys_rename(filsys_t *fs, const char *from, const char *to, unsigned int flags, int defer) {
    /* the same path twice is a no-op only if it exists: filsys_rename_in
     * looks the name up first */
    char fname[FILSYS_NAMEBUF], tname[FILSYS_NAMEBUF];
    size_t flen, tlen;
    int rc = split_path(from, &flen, fname, filsys_namemax(fs) + 1);
    if (!rc)
        rc = split_path(to, &tlen, tname, filsys_namemax(fs) + 1);
    if (rc)
        return rc;
    uint32_t sdino, tdino;
    rc = walk_path(fs, from, flen, &sdino, NULL);
    if (!rc)
        rc = walk_path(fs, to, tlen, &tdino, NULL);
    if (rc)
        return rc;
    return filsys_rename_in(fs, sdino, fname, tdino, tname, flags, defer);
}

int filsys_symlink(filsys_t *fs, const char *target, const char *linkpath) {
    char name[FILSYS_NAMEBUF];
    uint32_t dino;
    int rc = resolve_parent(fs, linkpath, &dino, name);
    if (rc)
        return rc;
    return filsys_symlink_in(fs, target, dino, name);
}

int filsys_truncate(filsys_t *fs, const char *path, off_t size) {
    uint32_t ino;
    int rc = path_lookup(fs, path, &ino, NULL);
    if (rc)
        return rc;
    return filsys_truncate_ino(fs, ino, size);
}

int filsys_chmod(filsys_t *fs, const char *path, mode_t mode) {
    uint32_t ino;
    int rc = path_lookup(fs, path, &ino, NULL);
    if (rc)
        return rc;
    return filsys_chmod_ino(fs, ino, mode);
}

int filsys_chown(filsys_t *fs, const char *path, uid_t uid, gid_t gid) {
    uint32_t ino;
    int rc = path_lookup(fs, path, &ino, NULL);
    if (rc)
        return rc;
    return filsys_chown_ino(fs, ino, uid, gid);
}

int filsys_utimens(filsys_t *fs, const char *path, const int64_t tv[2]) {
    uint32_t ino;
    int rc = path_lookup(fs, path, &ino, NULL);
    if (rc)
        return rc;
    return filsys_utimens_ino(fs, ino, tv);
}

int filsys_utimens_nsec(filsys_t *fs, const char *path, const int64_t sec[2],
                        const uint32_t nsec[2]) {
    uint32_t ino;
    int rc = path_lookup(fs, path, &ino, NULL);
    if (rc)
        return rc;
    return filsys_utimens_nsec_ino(fs, ino, sec, nsec);
}

ssize_t filsys_readlink(filsys_t *fs, const char *path, char *buf, size_t size) {
    uint32_t ino;
    int rc = path_lookup(fs, path, &ino, NULL);
    if (rc)
        return rc;
    return filsys_readlink_ino(fs, ino, buf, size);
}
