/* unixfs.h - the unixfs driver's mount and node structures.
 *
 * unixfs mounts a disk of one of the early UNIX file systems (PDP-7 to System
 * V Release 4) in the OpenBSD kernel.  The on-disk formats are the filsys
 * engine's (sys/unixfs/engine, copied in from filsys by tools/openbsd-drop.sh);
 * this driver is the VFS side: the mount, the vnodes and their operations, and
 * the kernel arms of the engine's seams (unixfs_kern.c).
 *
 * Phase 1 (docs/openbsd-native-fs/06-phases-and-risks.md): read-only, the
 * editions the engine mounts on a transport (V6, V7 and the V7 family).
 *
 * SPDX-License-Identifier: ISC */
#ifndef UNIXFS_UNIXFS_H
#define UNIXFS_UNIXFS_H

#include <unixfs/engine/filsys.h>

/* One mounted file system. */
struct unixfs_mount {
	struct mount	*um_mountp;
	struct vnode	*um_devvp;	/* the disk, opened FREAD */
	dev_t		 um_dev;
	uint64_t	 um_size;	/* bytes on the disk */
	filsys_t	*um_fs;		/* the engine's handle */
	uint32_t	 um_rootino;
	/* The engine is not reentrant (its caches are per mount): every call
	 * into it holds um_lock.  Data is copied out of the engine under the
	 * lock and moved to the user after it is dropped, so a fault on a page
	 * of this same file system cannot come back for the lock. */
	struct rwlock	 um_lock;
	struct mutex	 um_hashmtx;	/* the node hash */
	LIST_HEAD(unixfs_hashhead, unixfs_node) *um_hashtbl;
	u_long		 um_hashmask;
};

/* One inode in use: the vnode's private part.  The file system is read-only,
 * so the attributes are read once, when the node is made. */
struct unixfs_node {
	LIST_ENTRY(unixfs_node) un_hash;
	struct vnode	*un_vnode;
	struct unixfs_mount *un_ump;
	struct rrwlock	 un_lock;
	uint32_t	 un_ino;
	int		 un_hashed;	/* on um_hashtbl (not a loser of the
					 * race in unixfs_vget) */
	filsys_stat_t	 un_st;		/* mode, size, times, from the engine */
	uint32_t	 un_uid, un_gid; /* the owners recorded on the disk */
};

static inline struct unixfs_mount *
unixfs_ump(struct mount *mp)
{
	return mp->mnt_data;
}

static inline struct unixfs_node *
unixfs_np(struct vnode *vp)
{
	return vp->v_data;
}

/* The engine's errors are negative errno values. */
static inline int
unixfs_errno(int rc)
{
	return rc < 0 ? -rc : 0;
}

extern const struct vops unixfs_vops;

/* unixfs_vfsops.c */
int	unixfs_vget(struct mount *, ino_t, struct vnode **);
void	unixfs_hashrem(struct unixfs_node *);

/* unixfs_kern.c */
extern const filsys_io_t unixfs_io;
int	unixfs_disk_size(struct vnode *, struct proc *, uint64_t *);

/* unixfs_vnops.c */
int	unixfs_lookup(void *);
int	unixfs_open(void *);
int	unixfs_close(void *);
int	unixfs_access(void *);
int	unixfs_getattr(void *);
int	unixfs_setattr(void *);
int	unixfs_read(void *);
int	unixfs_ioctl(void *);
int	unixfs_fsync(void *);
int	unixfs_readdir(void *);
int	unixfs_readlink(void *);
int	unixfs_inactive(void *);
int	unixfs_reclaim(void *);
int	unixfs_lock(void *);
int	unixfs_unlock(void *);
int	unixfs_islocked(void *);
int	unixfs_pathconf(void *);
int	unixfs_print(void *);

#endif /* UNIXFS_UNIXFS_H */
