/* unixfs_super.c - mounting:
 *
 *	mount -t unixfs [-o edition=v7][,arch=NAME] DEVICE DIR
 *
 * SPDX-License-Identifier: ISC */
#include <linux/blkdev.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/module.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/statfs.h>

#include "unixfs.h"

enum { UNIXFS_SUPER_MAGIC = 0x756e6978 };	/* "unix" */

struct unixfs_opts {
	int edition;		/* FILSYS_*, or -1 while none is given */
	char *arch;
};

enum { Opt_edition, Opt_arch };

static const struct fs_parameter_spec unixfs_params[] = {
	fsparam_string("edition", Opt_edition),
	fsparam_string("arch", Opt_arch),
	{}
};

static int unixfs_parse_param(struct fs_context *fc, struct fs_parameter *param)
{
	struct unixfs_opts *o = fc->fs_private;
	struct fs_parse_result result;
	int opt;

	opt = fs_parse(fc, unixfs_params, param, &result);
	if (opt < 0)
		return opt;
	switch (opt) {
	case Opt_edition:
		o->edition = filsys_edition_by_name(param->string);
		if (o->edition < 0)
			return invalf(fc, "unixfs: unknown edition %s",
				      param->string);
		break;
	case Opt_arch:
		kfree(o->arch);
		o->arch = param->string;
		param->string = NULL;
		break;
	}
	return 0;
}

static int unixfs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct super_block *sb = dentry->d_sb;
	struct unixfs_sb *u = unixfs_sb(sb);
	filsys_statfs_t st;
	unsigned int nofs;
	int rc;

	nofs = unixfs_lock(u);
	rc = filsys_statfs(u->fs, &st);
	unixfs_unlock(u, nofs);
	if (rc)
		return rc;
	buf->f_type = UNIXFS_SUPER_MAGIC;
	buf->f_bsize = st.bsize;
	buf->f_blocks = st.blocks;
	buf->f_bfree = st.bfree;
	buf->f_bavail = st.bavail;
	buf->f_files = st.files;
	buf->f_ffree = st.ffree;
	buf->f_namelen = st.namemax;
	buf->f_fsid = u64_to_fsid(huge_encode_dev(sb->s_bdev->bd_dev));
	return 0;
}

static void unixfs_put_super(struct super_block *sb)
{
	struct unixfs_sb *u = unixfs_sb(sb);
	unsigned int nofs = unixfs_lock(u);

	filsys_close(u->fs);
	unixfs_unlock(u, nofs);
	mutex_destroy(&u->lock);
	kfree(u);
	sb->s_fs_info = NULL;
}

/* The edition mounted, which need not have been given: mount(8) lists it. */
static int unixfs_show_options(struct seq_file *m, struct dentry *root)
{
	struct unixfs_sb *u = root->d_sb->s_fs_info;
	int edition = filsys_edition(u->fs);
	const filsys_format_t *f;
	size_t i;

	for (i = 0; (f = filsys_format_nth(i)) != NULL; i++)
		if (f->edition == edition) {
			seq_printf(m, ",edition=%s", f->name);
			break;
		}
	return 0;
}

static const struct super_operations unixfs_sops = {
	.statfs		= unixfs_statfs,
	.put_super	= unixfs_put_super,
	.show_options	= unixfs_show_options,
};

static int unixfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct unixfs_opts *o = fc->fs_private;
	const char *why = NULL;
	struct unixfs_sb *u;
	struct inode *root;
	unsigned int nofs;
	int rc;

	if (!sb_min_blocksize(sb, 512))
		return -EINVAL;
	sb->s_flags |= SB_RDONLY | SB_NOATIME;
	sb->s_iflags |= SB_I_NODEV;
	sb->s_magic = UNIXFS_SUPER_MAGIC;
	sb->s_op = &unixfs_sops;
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_time_min = 0;
	sb->s_time_max = U32_MAX;

	u = kzalloc(sizeof(*u), GFP_KERNEL);
	if (!u)
		return -ENOMEM;
	mutex_init(&u->lock);
	sb->s_fs_info = u;

	nofs = unixfs_lock(u);
	rc = filsys_open_io(&u->fs, o->edition, &unixfs_io, sb,
			    bdev_nr_bytes(sb->s_bdev), 1, 0, 0, o->arch, 0,
			    &why);
	if (rc == 0) {
		/* A kernel mount shows the owners on the disk. */
		filsys_set_disk_owners(u->fs, 1);
		u->rootino = filsys_rootino(u->fs);
	}
	unixfs_unlock(u, nofs);
	if (rc) {
		if (why)
			errorf(fc, "unixfs: %s", why);
		goto fail;
	}

	root = unixfs_iget(sb, u->rootino);
	if (IS_ERR(root)) {
		rc = PTR_ERR(root);
		goto fail_close;
	}
	if (!S_ISDIR(root->i_mode)) {
		iput(root);
		rc = -EINVAL;
		goto fail_close;
	}
	sb->s_root = d_make_root(root);
	if (!sb->s_root) {
		rc = -ENOMEM;
		goto fail_close;
	}
	return 0;

	/* No s_root, so put_super is not called: undone here. */
fail_close:
	nofs = unixfs_lock(u);
	filsys_close(u->fs);
	unixfs_unlock(u, nofs);
fail:
	mutex_destroy(&u->lock);
	kfree(u);
	sb->s_fs_info = NULL;
	return rc;
}

static int unixfs_get_tree(struct fs_context *fc)
{
	return get_tree_bdev(fc, unixfs_fill_super);
}

static int unixfs_reconfigure(struct fs_context *fc)
{
	if (!(fc->sb_flags & SB_RDONLY))
		return -EROFS;
	return 0;
}

static void unixfs_free_fc(struct fs_context *fc)
{
	struct unixfs_opts *o = fc->fs_private;

	if (o) {
		kfree(o->arch);
		kfree(o);
	}
}

static const struct fs_context_operations unixfs_context_ops = {
	.parse_param	= unixfs_parse_param,
	.get_tree	= unixfs_get_tree,
	.reconfigure	= unixfs_reconfigure,
	.free		= unixfs_free_fc,
};

static int unixfs_init_fs_context(struct fs_context *fc)
{
	struct unixfs_opts *o = kzalloc(sizeof(*o), GFP_KERNEL);

	if (!o)
		return -ENOMEM;
	o->edition = FILSYS_UNIX;	/* look at the disk */
	fc->fs_private = o;
	fc->ops = &unixfs_context_ops;
	return 0;
}

static struct file_system_type unixfs_type = {
	.owner			= THIS_MODULE,
	.name			= "unixfs",
	.init_fs_context	= unixfs_init_fs_context,
	.parameters		= unixfs_params,
	.kill_sb		= kill_block_super,
	.fs_flags		= FS_REQUIRES_DEV,
};
MODULE_ALIAS_FS("unixfs");

static int __init unixfs_init(void)
{
	return register_filesystem(&unixfs_type);
}

static void __exit unixfs_exit(void)
{
	unregister_filesystem(&unixfs_type);
}

module_init(unixfs_init);
module_exit(unixfs_exit);
MODULE_DESCRIPTION("Research and early UNIX file systems (read-only)");
MODULE_LICENSE("Dual BSD/GPL");
