/* unixfs_inode.c - inodes, names, directories and data.
 *
 * The VFS inode cache is keyed by the inode number, and an inode keeps nothing
 * of its own: the engine is asked by number.  Reading goes through the page
 * cache, which is what mmap and exec map.  write(2) goes straight to the
 * engine: what a shared mapping dirtied is flushed before it, and the pages it
 * wrote over are dropped after it.
 *
 * An unlinked file that is still open stays allocated (the engine's "defer")
 * and is freed when its inode is evicted.  A removed directory is freed at
 * once: its inode is then unhashed, so that the number, when it is used again,
 * gets a new inode and the old one is never passed to the engine.
 *
 * SPDX-License-Identifier: ISC */
#include <linux/blkdev.h>
#include <linux/cred.h>
#include <linux/pagemap.h>
#include <linux/splice.h>
#include <linux/mm.h>
#include <linux/version.h>
#include <linux/writeback.h>
#include <linux/slab.h>
#include <linux/uio.h>

#include "unixfs.h"

enum { UNIXFS_CHUNK = 16384 };

/* A page of a file, for read, splice, mmap and exec: the engine's bytes, and
 * zeros past the end.  The folio is locked, which comes before the engine
 * lock, never after it. */
static int unixfs_read_folio(struct file *file, struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct unixfs_sb *u = unixfs_sb(inode->i_sb);
	size_t len = folio_size(folio);
	uint8_t *addr = kmap_local_folio(folio, 0);
	unsigned int nofs;
	ssize_t got;

	nofs = unixfs_lock(u);
	got = filsys_read_ino(u->fs, inode->i_ino, addr, len, folio_pos(folio));
	unixfs_unlock(u, nofs);
	if (got >= 0)
		memset(addr + got, 0, len - got);
	kunmap_local(addr);
	flush_dcache_folio(folio);
	folio_end_read(folio, got >= 0);
	return got < 0 ? got : 0;
}

/* Put a locked page's bytes, up to the end of the file, on the disk. */
static int unixfs_put_folio(struct inode *inode, struct folio *folio)
{
	struct unixfs_sb *u = unixfs_sb(inode->i_sb);
	loff_t pos = folio_pos(folio), size;
	unsigned int nofs;
	ssize_t n = 0, got = 0;
	uint8_t *addr = kmap_local_folio(folio, 0);

	nofs = unixfs_lock(u);
	size = i_size_read(inode);
	if (pos < size) {
		n = min_t(loff_t, folio_size(folio), size - pos);
		got = filsys_write_ino(u->fs, inode->i_ino, addr, n, pos);
	}
	unixfs_unlock(u, nofs);
	kunmap_local(addr);
	if (got == n)
		return 0;
	return got < 0 ? got : -ENOSPC;
}

/* The pages a shared mapping dirtied. */
static int unixfs_writepages(struct address_space *mapping,
			     struct writeback_control *wbc)
{
	struct folio *folio = NULL;
	int err = 0;

	while ((folio = writeback_iter(mapping, wbc, folio, &err))) {
		folio_start_writeback(folio);
		err = unixfs_put_folio(mapping->host, folio);
		if (err)
			mapping_set_error(mapping, err);
		folio_unlock(folio);
		folio_end_writeback(folio);
	}
	return err;
}

static const struct address_space_operations unixfs_aops = {
	.read_folio	= unixfs_read_folio,
	.writepages	= unixfs_writepages,
	.dirty_folio	= filemap_dirty_folio,
	.migrate_folio	= filemap_migrate_folio,
};

/* A first store into a page of a shared mapping.  The page is written at once,
 * so that the blocks under a hole are had here, where a full disk can still
 * be told (SIGBUS), and writeback has none left to find. */
static vm_fault_t unixfs_page_mkwrite(struct vm_fault *vmf)
{
	struct inode *inode = file_inode(vmf->vma->vm_file);
	struct folio *folio = page_folio(vmf->page);
	vm_fault_t ret = VM_FAULT_LOCKED;

	sb_start_pagefault(inode->i_sb);
	file_update_time(vmf->vma->vm_file);
	filemap_invalidate_lock_shared(inode->i_mapping);
	folio_lock(folio);
	if (folio->mapping != inode->i_mapping ||
	    folio_pos(folio) >= i_size_read(inode)) {
		folio_unlock(folio);
		ret = VM_FAULT_NOPAGE;
	} else if (unixfs_put_folio(inode, folio)) {
		folio_unlock(folio);
		ret = VM_FAULT_SIGBUS;
	} else {
		folio_mark_dirty(folio);
		folio_wait_stable(folio);
	}
	filemap_invalidate_unlock_shared(inode->i_mapping);
	sb_end_pagefault(inode->i_sb);
	return ret;
}

static const struct vm_operations_struct unixfs_vm_ops = {
	.fault		= filemap_fault,
	.map_pages	= filemap_map_pages,
	.page_mkwrite	= unixfs_page_mkwrite,
};

static int unixfs_mmap(struct file *file, struct vm_area_struct *vma)
{
	file_accessed(file);
	vma->vm_ops = &unixfs_vm_ops;
	return 0;
}

/* The VFS inode's attributes from the engine's.  The engine lock is held. */
static void unixfs_set_attrs(struct inode *inode, const filsys_stat_t *st)
{
	inode->i_mode = st->mode;
	set_nlink(inode, st->nlink);
	i_uid_write(inode, st->uid);
	i_gid_write(inode, st->gid);
	i_size_write(inode, st->size);
	inode->i_blocks = DIV_ROUND_UP_ULL(st->bytes, 512);
	inode_set_atime(inode, st->atime, st->atime_nsec);
	inode_set_mtime(inode, st->mtime, st->mtime_nsec);
	inode_set_ctime(inode, st->ctime, st->ctime_nsec);
	/* chflags: the VFS then refuses what the engine would, and a shared
	 * writable mapping besides */
	inode_set_flags(inode,
		(st->flags & FILSYS_FL_IMMUTABLE ? S_IMMUTABLE : 0) |
		(st->flags & FILSYS_FL_APPEND ? S_APPEND : 0),
		S_IMMUTABLE | S_APPEND);
}

/* The attributes of inode `ino` if it is in use: 1, or 0 if it is free, or an
 * error.  Free is a mode word of zero; a V6 inode's stat cannot say, as a mode
 * with no type bits is a regular file there.  The engine lock is held. */
static int unixfs_stat_used(struct unixfs_sb *u, uint32_t ino,
			    filsys_stat_t *st)
{
	filsys_inode_t *di = kmalloc(sizeof(*di), GFP_KERNEL);
	int rc;

	if (!di)
		return -ENOMEM;
	rc = filsys_read_inode(u->fs, ino, di);
	if (!rc && di->mode) {
		rc = filsys_stat_inode(u->fs, di, st);
		if (!rc)
			rc = 1;
	}
	kfree(di);
	return rc;
}

/* Read the attributes again after a change.  The engine lock is held. */
static void unixfs_refresh(struct inode *inode)
{
	filsys_stat_t st;

	if (!inode_unhashed(inode) &&
	    unixfs_stat_used(unixfs_sb(inode->i_sb), inode->i_ino, &st) == 1)
		unixfs_set_attrs(inode, &st);
}

/* A name of `inode` has been removed: if the engine freed it, this inode is
 * done with.  The engine lock is held, so the number is not yet anyone's. */
static void unixfs_removed(struct inode *inode)
{
	filsys_stat_t st;
	int rc = unixfs_stat_used(unixfs_sb(inode->i_sb), inode->i_ino, &st);

	if (rc == 1) {
		unixfs_set_attrs(inode, &st);
	} else {
		clear_nlink(inode);
		/* Unreadable, the inode may still be in use: left alone. */
		if (rc == 0)
			remove_inode_hash(inode);
	}
}

void unixfs_evict_inode(struct inode *inode)
{
	struct unixfs_sb *u = unixfs_sb(inode->i_sb);

	truncate_inode_pages_final(&inode->i_data);
	/* The last reference to an unlinked file: free it now. */
	if (!inode->i_nlink && !inode_unhashed(inode) && !is_bad_inode(inode) &&
	    u->writable) {
		unsigned int nofs = unixfs_lock(u);
		filsys_stat_t st;

		if (unixfs_stat_used(u, inode->i_ino, &st) == 1 &&
		    st.nlink == 0 &&
		    filsys_free_ino(u->fs, inode->i_ino))
			pr_warn("unixfs: inode %lu not freed, run fsck\n",
				(unsigned long)inode->i_ino);
		unixfs_unlock(u, nofs);
	}
	clear_inode(inode);
}

static int unixfs_fsync(struct file *file, loff_t start, loff_t end,
			int datasync)
{
	struct super_block *sb = file_inode(file)->i_sb;
	struct unixfs_sb *u = unixfs_sb(sb);
	unsigned int nofs;
	int rc = 0;

	if (!u->writable)
		return 0;
	rc = file_write_and_wait_range(file, start, end);
	if (rc)
		return rc;
	nofs = unixfs_lock(u);
	rc = filsys_sync(u->fs);
	unixfs_unlock(u, nofs);
	return rc ? rc : blkdev_issue_flush(sb->s_bdev);
}

static ssize_t unixfs_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct file *file = iocb->ki_filp;
	struct inode *inode = file_inode(file);
	struct unixfs_sb *u = unixfs_sb(inode->i_sb);
	ssize_t done = 0, ret;
	unsigned int nofs;
	uint8_t *buf = NULL;
	loff_t from_pos = 0;

	inode_lock(inode);
	ret = generic_write_checks(iocb, from);
	if (ret <= 0)
		goto out;
	ret = file_modified(file);
	if (ret)
		goto out;
	/* from the old end, if the write begins past it */
	from_pos = min_t(loff_t, iocb->ki_pos, i_size_read(inode));
	ret = filemap_write_and_wait_range(inode->i_mapping, from_pos,
					   iocb->ki_pos + iov_iter_count(from) - 1);
	if (ret)
		goto out;
	buf = kvmalloc(UNIXFS_CHUNK, GFP_KERNEL);
	if (!buf) {
		ret = -ENOMEM;
		goto out;
	}
	while (iov_iter_count(from)) {
		size_t n = min_t(size_t, iov_iter_count(from), UNIXFS_CHUNK);
		size_t copied = copy_from_iter(buf, n, from);
		ssize_t got;

		if (!copied) {
			ret = -EFAULT;
			break;
		}
		nofs = unixfs_lock(u);
		got = filsys_write_ino(u->fs, inode->i_ino, buf, copied,
				       iocb->ki_pos);
		unixfs_unlock(u, nofs);
		if (got > 0) {
			iocb->ki_pos += got;
			done += got;
		}
		if (got != (ssize_t)copied) {
			/* What did not reach the disk was not written. */
			iov_iter_revert(from, copied - (got > 0 ? got : 0));
			ret = got < 0 ? got : -ENOSPC;
			break;
		}
		cond_resched();
	}
	nofs = unixfs_lock(u);
	unixfs_refresh(inode);
	unixfs_unlock(u, nofs);
	if (done && invalidate_inode_pages2_range(inode->i_mapping,
						  from_pos >> PAGE_SHIFT,
						  (iocb->ki_pos - 1) >> PAGE_SHIFT))
		pr_warn_ratelimited("unixfs: inode %lu: stale pages kept\n",
				    (unsigned long)inode->i_ino);
out:
	inode_unlock(inode);
	kvfree(buf);
	return done ? done : ret;
}

static int unixfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
			  struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	struct unixfs_sb *u = unixfs_sb(inode->i_sb);
	unsigned int nofs, valid;
	loff_t old;
	int rc;

	rc = setattr_prepare(idmap, dentry, attr);
	if (rc)
		return rc;
	valid = attr->ia_valid;
	old = i_size_read(inode);
	/* no page is read in while its blocks are being taken away */
	if (valid & ATTR_SIZE)
		filemap_invalidate_lock(inode->i_mapping);
	nofs = unixfs_lock(u);
	/* A removed directory's number may be another file's by now. */
	if (inode_unhashed(inode)) {
		rc = -ENOENT;
		goto out;
	}
	if (valid & ATTR_SIZE)
		rc = filsys_truncate_ino(u->fs, inode->i_ino, attr->ia_size);
	if (!rc && (valid & (ATTR_UID | ATTR_GID)))
		rc = filsys_chown_ino(u->fs, inode->i_ino,
			valid & ATTR_UID ?
				from_kuid(&init_user_ns, attr->ia_uid) :
				(uid_t)-1,
			valid & ATTR_GID ?
				from_kgid(&init_user_ns, attr->ia_gid) :
				(gid_t)-1);
	if (!rc && (valid & ATTR_MODE))
		rc = filsys_chmod_ino(u->fs, inode->i_ino,
				      attr->ia_mode & 07777);
	if (!rc && (valid & (ATTR_ATIME | ATTR_MTIME))) {
		int64_t tv[2] = { attr->ia_atime.tv_sec, attr->ia_mtime.tv_sec };
		uint32_t ns[2];

		ns[0] = valid & ATTR_ATIME ? attr->ia_atime.tv_nsec :
			FILSYS_NSEC_OMIT;
		ns[1] = valid & ATTR_MTIME ? attr->ia_mtime.tv_nsec :
			FILSYS_NSEC_OMIT;
		rc = filsys_utimens_nsec_ino(u->fs, inode->i_ino, tv, ns);
	}
	unixfs_refresh(inode);
out:
	unixfs_unlock(u, nofs);
	if (valid & ATTR_SIZE) {
		if (!rc) {
			loff_t size = i_size_read(inode);

			if (size > old)
				pagecache_isize_extended(inode, old, size);
			truncate_pagecache(inode, size);
		}
		filemap_invalidate_unlock(inode->i_mapping);
	}
	return rc;
}

/* Make `dentry` in `dir`: a file, directory, device, pipe, socket or, with a
 * target, a symbolic link. */
static int unixfs_make(struct inode *dir, struct dentry *dentry, umode_t mode,
		       dev_t dev, const char *target)
{
	struct unixfs_sb *u = unixfs_sb(dir->i_sb);
	const char *name = dentry->d_name.name;
	uid_t uid = from_kuid(&init_user_ns, current_fsuid());
	gid_t gid = from_kgid(&init_user_ns, dir->i_mode & S_ISGID ?
					     dir->i_gid : current_fsgid());
	uint32_t ino = 0;
	uint64_t rdev = 0;
	struct inode *inode;
	unsigned int nofs;
	int rc;

	if (S_ISCHR(mode) || S_ISBLK(mode)) {
		rc = filsys_devword(u->fs, MAJOR(dev), MINOR(dev), &rdev);
		if (rc)
			return rc;
	}
	nofs = unixfs_lock(u);
	if (target)
		rc = filsys_symlink_in(u->fs, target, dir->i_ino, name);
	else if (S_ISREG(mode))
		rc = filsys_create_in(u->fs, dir->i_ino, name, mode, uid, gid,
				      &ino);
	else if (S_ISDIR(mode))
		rc = filsys_mkdir_in(u->fs, dir->i_ino, name,
				     (mode & 07777) | (dir->i_mode & S_ISGID),
				     uid, gid);
	else
		rc = filsys_mknod_in(u->fs, dir->i_ino, name, mode, rdev, uid,
				     gid);
	if (!rc && !ino)
		rc = filsys_walk(u->fs, dir->i_ino, name, &ino);
	/* The engine's symbolic links are made without an owner. */
	if (!rc && target)
		rc = filsys_chown_ino(u->fs, ino, uid, gid);
	unixfs_refresh(dir);
	unixfs_unlock(u, nofs);
	if (rc)
		return rc;
	inode = unixfs_iget(dir->i_sb, ino);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	d_instantiate(dentry, inode);
	return 0;
}

static int unixfs_create(struct mnt_idmap *idmap, struct inode *dir,
			 struct dentry *dentry, umode_t mode, bool excl)
{
	return unixfs_make(dir, dentry, S_IFREG | (mode & 07777), 0, NULL);
}

static int unixfs_mknod(struct mnt_idmap *idmap, struct inode *dir,
			struct dentry *dentry, umode_t mode, dev_t dev)
{
	return unixfs_make(dir, dentry, mode, dev, NULL);
}

static int unixfs_symlink(struct mnt_idmap *idmap, struct inode *dir,
			  struct dentry *dentry, const char *target)
{
	return unixfs_make(dir, dentry, S_IFLNK | 0777, 0, target);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
static struct dentry *unixfs_mkdir(struct mnt_idmap *idmap, struct inode *dir,
				   struct dentry *dentry, umode_t mode)
{
	return ERR_PTR(unixfs_make(dir, dentry, S_IFDIR | (mode & 07777), 0,
				   NULL));
}
#else
static int unixfs_mkdir(struct mnt_idmap *idmap, struct inode *dir,
			struct dentry *dentry, umode_t mode)
{
	return unixfs_make(dir, dentry, S_IFDIR | (mode & 07777), 0, NULL);
}
#endif

static int unixfs_link(struct dentry *old, struct inode *dir,
		       struct dentry *dentry)
{
	struct inode *inode = d_inode(old);
	struct unixfs_sb *u = unixfs_sb(dir->i_sb);
	unsigned int nofs;
	int rc;

	nofs = unixfs_lock(u);
	rc = filsys_link_in(u->fs, inode->i_ino, dir->i_ino,
			    dentry->d_name.name);
	unixfs_refresh(inode);
	unixfs_refresh(dir);
	unixfs_unlock(u, nofs);
	if (rc)
		return rc;
	ihold(inode);
	d_instantiate(dentry, inode);
	return 0;
}

static int unixfs_unlink(struct inode *dir, struct dentry *dentry)
{
	struct unixfs_sb *u = unixfs_sb(dir->i_sb);
	unsigned int nofs;
	int rc;

	nofs = unixfs_lock(u);
	rc = filsys_unlink_in(u->fs, dir->i_ino, dentry->d_name.name, 1);
	if (!rc)
		unixfs_removed(d_inode(dentry));
	unixfs_refresh(dir);
	unixfs_unlock(u, nofs);
	return rc;
}

static int unixfs_rmdir(struct inode *dir, struct dentry *dentry)
{
	struct unixfs_sb *u = unixfs_sb(dir->i_sb);
	unsigned int nofs;
	int rc;

	nofs = unixfs_lock(u);
	rc = filsys_rmdir_in(u->fs, dir->i_ino, dentry->d_name.name);
	if (!rc)
		unixfs_removed(d_inode(dentry));
	unixfs_refresh(dir);
	unixfs_unlock(u, nofs);
	return rc;
}

static int unixfs_rename(struct mnt_idmap *idmap, struct inode *old_dir,
			 struct dentry *old, struct inode *new_dir,
			 struct dentry *new, unsigned int flags)
{
	struct unixfs_sb *u = unixfs_sb(old_dir->i_sb);
	struct inode *target = d_inode(new);
	unsigned int nofs;
	int rc;

	/* The engine's one flag is Linux's RENAME_NOREPLACE, by number too. */
	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;
	nofs = unixfs_lock(u);
	rc = filsys_rename_in(u->fs, old_dir->i_ino, old->d_name.name,
			      new_dir->i_ino, new->d_name.name, flags, 1);
	if (!rc && target && target != d_inode(old))
		unixfs_removed(target);
	unixfs_refresh(d_inode(old));
	unixfs_refresh(old_dir);
	unixfs_refresh(new_dir);
	unixfs_unlock(u, nofs);
	return rc;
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
	down_read(&u->remount);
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
	up_read(&u->remount);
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
	.read_iter	= generic_file_read_iter,
	.write_iter	= unixfs_write_iter,
	.mmap		= unixfs_mmap,
	.splice_read	= filemap_splice_read,
	.splice_write	= iter_file_splice_write,
	.fsync		= unixfs_fsync,
	.open		= generic_file_open,
};

static const struct file_operations unixfs_dir_fops = {
	.llseek		= generic_file_llseek,
	.read		= generic_read_dir,
	.iterate_shared	= unixfs_readdir,
	.fsync		= unixfs_fsync,
};

static const struct inode_operations unixfs_dir_iops = {
	.lookup		= unixfs_lookup,
	.create		= unixfs_create,
	.link		= unixfs_link,
	.unlink		= unixfs_unlink,
	.symlink	= unixfs_symlink,
	.mkdir		= unixfs_mkdir,
	.rmdir		= unixfs_rmdir,
	.mknod		= unixfs_mknod,
	.rename		= unixfs_rename,
	.setattr	= unixfs_setattr,
};

static const struct inode_operations unixfs_symlink_iops = {
	.get_link	= unixfs_get_link,
	.setattr	= unixfs_setattr,
};

/* Regular files, devices, pipes and sockets. */
static const struct inode_operations unixfs_file_iops = {
	.setattr	= unixfs_setattr,
};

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
	filsys_stat_t st;
	unsigned int nofs;
	int rc;

	inode = iget_locked(sb, ino);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!unixfs_inode_is_new(inode))
		return inode;

	nofs = unixfs_lock(u);
	rc = unixfs_stat_used(u, ino, &st);
	unixfs_unlock(u, nofs);
	if (rc != 1) {
		iget_failed(inode);
		return ERR_PTR(rc ? rc : -ENOENT);
	}

	unixfs_set_attrs(inode, &st);

	if (S_ISREG(inode->i_mode)) {
		inode->i_op = &unixfs_file_iops;
		inode->i_fop = &unixfs_file_fops;
		inode->i_mapping->a_ops = &unixfs_aops;
	} else if (S_ISDIR(inode->i_mode)) {
		inode->i_op = &unixfs_dir_iops;
		inode->i_fop = &unixfs_dir_fops;
	} else if (S_ISLNK(inode->i_mode)) {
		inode->i_op = &unixfs_symlink_iops;
		inode_nohighmem(inode);
	} else {
		inode->i_op = &unixfs_file_iops;
		/* Numbers Linux cannot hold make device 0, which opens
		 * nothing, not some other device's. */
		init_special_inode(inode, inode->i_mode,
				   st.rdev_major > 0xfff ||
				   st.rdev_minor > MINORMASK ? MKDEV(0, 0) :
				   MKDEV(st.rdev_major, st.rdev_minor));
	}
	unlock_new_inode(inode);
	return inode;
}
