/* unixfs_inode.c - inodes, names, directories and data.
 *
 * The VFS inode cache is keyed by the inode number, and an inode keeps nothing
 * of its own: the engine is asked by number.  There is no page cache, so no
 * mmap: read copies through the engine.
 *
 * SPDX-License-Identifier: ISC */
#include <linux/version.h>
#include <linux/slab.h>
#include <linux/uio.h>

#include "unixfs.h"

enum { UNIXFS_CHUNK = 16384 };

static ssize_t unixfs_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct unixfs_sb *u = unixfs_sb(inode->i_sb);
	loff_t size = i_size_read(inode);
	ssize_t done = 0, err = 0;
	uint8_t *buf;

	if (iocb->ki_pos < 0)
		return -EINVAL;
	if (!iov_iter_count(to) || iocb->ki_pos >= size)
		return 0;
	buf = kvmalloc(UNIXFS_CHUNK, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	while (iov_iter_count(to) && iocb->ki_pos < size) {
		size_t n = min_t(size_t, iov_iter_count(to), UNIXFS_CHUNK);
		size_t copied;
		unsigned int nofs;
		ssize_t got;

		n = min_t(loff_t, n, size - iocb->ki_pos);
		nofs = unixfs_lock(u);
		got = filsys_read_ino(u->fs, inode->i_ino, buf, n, iocb->ki_pos);
		unixfs_unlock(u, nofs);
		if (got <= 0) {
			err = got;
			break;
		}
		copied = copy_to_iter(buf, got, to);
		iocb->ki_pos += copied;
		done += copied;
		if (copied != got) {
			err = -EFAULT;
			break;
		}
	}
	kvfree(buf);
	return done ? done : err;
}

static int unixfs_readdir(struct file *file, struct dir_context *ctx)
{
	struct inode *dir = file_inode(file);
	struct unixfs_sb *u = unixfs_sb(dir->i_sb);
	filsys_iter_t it;
	const char *name;
	uint64_t next;
	uint16_t namlen;
	uint32_t ino;
	unsigned int nofs;
	char *copy;
	int rc;

	copy = kmalloc(NAME_MAX, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	nofs = unixfs_lock(u);
	rc = filsys_dir_seek(u->fs, dir->i_ino, ctx->pos, &it);
	unixfs_unlock(u, nofs);
	if (rc)
		goto out;
	for (;;) {
		bool usable;

		nofs = unixfs_lock(u);
		rc = filsys_dir_next(&it, &ino, &name, &namlen, &next);
		/* A name no path could reach is not listed. */
		usable = rc > 0 && ino != 0 && namlen != 0 &&
			 namlen <= NAME_MAX && !memchr(name, '/', namlen) &&
			 !memchr(name, '\0', namlen);
		if (usable)
			memcpy(copy, name, namlen);
		unixfs_unlock(u, nofs);
		if (rc <= 0)
			break;
		/* dir_emit writes to the user: the lock is not held. */
		if (usable && !dir_emit(ctx, copy, namlen, ino, DT_UNKNOWN)) {
			rc = 0;
			break;
		}
		ctx->pos = next;
		cond_resched();
	}
	nofs = unixfs_lock(u);
	filsys_dir_release(&it);
	unixfs_unlock(u, nofs);
out:
	kfree(copy);
	return rc < 0 ? rc : 0;
}

static struct dentry *unixfs_lookup(struct inode *dir, struct dentry *dentry,
				    unsigned int flags)
{
	struct unixfs_sb *u = unixfs_sb(dir->i_sb);
	struct inode *inode = NULL;
	unsigned int nofs;
	uint32_t ino;
	int rc;

	nofs = unixfs_lock(u);
	rc = filsys_walk(u->fs, dir->i_ino, dentry->d_name.name, &ino);
	unixfs_unlock(u, nofs);
	if (rc == 0)
		inode = unixfs_iget(dir->i_sb, ino);
	else if (rc != -ENOENT)
		return ERR_PTR(rc);
	return d_splice_alias(inode, dentry);
}

static const char *unixfs_get_link(struct dentry *dentry, struct inode *inode,
				   struct delayed_call *done)
{
	struct unixfs_sb *u = unixfs_sb(inode->i_sb);
	unsigned int nofs;
	ssize_t n;
	char *buf;

	if (!dentry)
		return ERR_PTR(-ECHILD);
	buf = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);
	nofs = unixfs_lock(u);
	n = filsys_readlink_ino(u->fs, inode->i_ino, buf, PATH_MAX - 1);
	unixfs_unlock(u, nofs);
	if (n < 0) {
		kfree(buf);
		return ERR_PTR(n);
	}
	buf[n] = '\0';
	set_delayed_call(done, kfree_link, buf);
	return buf;
}

static const struct file_operations unixfs_file_fops = {
	.llseek		= generic_file_llseek,
	.read_iter	= unixfs_read_iter,
	.open		= generic_file_open,
};

static const struct file_operations unixfs_dir_fops = {
	.llseek		= generic_file_llseek,
	.read		= generic_read_dir,
	.iterate_shared	= unixfs_readdir,
};

static const struct inode_operations unixfs_dir_iops = {
	.lookup		= unixfs_lookup,
};

static const struct inode_operations unixfs_symlink_iops = {
	.get_link	= unixfs_get_link,
};

static const struct inode_operations unixfs_file_iops = { };

/* Is this inode one iget_locked() has just made?  6.19 hid the state word. */
static bool unixfs_inode_is_new(struct inode *inode)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
	return inode_state_read_once(inode) & I_NEW;
#else
	return inode->i_state & I_NEW;
#endif
}

struct inode *unixfs_iget(struct super_block *sb, uint32_t ino)
{
	struct unixfs_sb *u = unixfs_sb(sb);
	struct inode *inode;
	filsys_inode_t di;
	filsys_stat_t st;
	unsigned int nofs;
	int rc;

	inode = iget_locked(sb, ino);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!unixfs_inode_is_new(inode))
		return inode;

	nofs = unixfs_lock(u);
	rc = filsys_read_inode(u->fs, ino, &di);
	if (rc == 0)
		rc = filsys_stat_inode(u->fs, &di, &st);
	unixfs_unlock(u, nofs);
	if (rc == 0 && !(st.mode & S_IFMT))
		rc = -ENOENT;
	if (rc) {
		iget_failed(inode);
		return ERR_PTR(rc);
	}

	inode->i_mode = st.mode;
	set_nlink(inode, st.nlink);
	i_uid_write(inode, st.uid);
	i_gid_write(inode, st.gid);
	i_size_write(inode, st.size);
	inode->i_blocks = DIV_ROUND_UP_ULL(st.bytes, 512);
	inode_set_atime(inode, st.atime, 0);
	inode_set_mtime(inode, st.mtime, 0);
	inode_set_ctime(inode, st.ctime, 0);

	if (S_ISREG(inode->i_mode)) {
		inode->i_op = &unixfs_file_iops;
		inode->i_fop = &unixfs_file_fops;
	} else if (S_ISDIR(inode->i_mode)) {
		inode->i_op = &unixfs_dir_iops;
		inode->i_fop = &unixfs_dir_fops;
	} else if (S_ISLNK(inode->i_mode)) {
		inode->i_op = &unixfs_symlink_iops;
		inode_nohighmem(inode);
	} else {
		init_special_inode(inode, inode->i_mode,
				   MKDEV(st.rdev >> 8, st.rdev & 0xff));
	}
	unlock_new_inode(inode);
	return inode;
}
