/* unixfs.h - the Linux unixfs driver: what its files share.
 *
 * The on-disk formats are the filsys engine's (engine/, copied in from filsys
 * by tools/linux-drop.sh); this driver is the VFS side.
 *
 * Read and write, the editions the engine mounts on a transport.  There is no
 * page cache: a program on the disk cannot be run or mapped.
 *
 * SPDX-License-Identifier: ISC */
#ifndef UNIXFS_LINUX_H
#define UNIXFS_LINUX_H

#include <linux/fs.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/sched/mm.h>

#include "filsys_ops.h"

/* One mounted file system: sb->s_fs_info. */
struct unixfs_sb {
	filsys_t *fs;		/* the engine's handle */
	uint32_t rootino;
	bool writable;		/* the transport may write */
	char *arch;		/* byte order asked for, or NULL */
	/* The engine is not reentrant: every call into it holds this.  Data is
	 * copied out of the engine under the lock and moved to the user after
	 * it is dropped. */
	struct mutex lock;
	/* A remount closes the handle: whoever keeps something of it while the
	 * lock is dropped (a directory iterator) holds this for reading. */
	struct rw_semaphore remount;
};

static inline struct unixfs_sb *unixfs_sb(struct super_block *sb)
{
	return sb->s_fs_info;
}

/* Take and give back the engine.  Its allocations are GFP_KERNEL; the scope
 * keeps reclaim from coming back into a file system while the lock is held. */
static inline unsigned int unixfs_lock(struct unixfs_sb *u)
{
	mutex_lock(&u->lock);
	return memalloc_nofs_save();
}

static inline void unixfs_unlock(struct unixfs_sb *u, unsigned int nofs)
{
	memalloc_nofs_restore(nofs);
	mutex_unlock(&u->lock);
}

/* unixfs_kern.c */
extern const filsys_io_t unixfs_io;

/* unixfs_inode.c */
struct inode *unixfs_iget(struct super_block *sb, uint32_t ino);
void unixfs_evict_inode(struct inode *inode);

#endif /* UNIXFS_LINUX_H */
