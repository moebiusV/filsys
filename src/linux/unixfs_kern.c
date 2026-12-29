/* unixfs_kern.c - the Linux kernel's side of the engine's seams.
 *
 * The engine reaches the world only through a few seams; in userspace
 * filsys_dev.c and filsys_alloc_user.c fill them, here this file does:
 *
 *   the transport (filsys_io_t): byte reads of the disk through the buffer
 *	cache, a device block at a time;
 *   filsys_alloc/filsys_free: kvmalloc;
 *   filsys_now: the wall clock;
 *   printf (and puts): the engine's messages, to the kernel log;
 *   filsys_host_*, filsys_dev_size: the host's files, which a kernel mount
 *	never opens, refuse;
 *   filsys_label_bind: a disk label is the kernel's own business, refused;
 *   filsys_check_common: fsck is not run in the kernel, refused.
 *
 * SPDX-License-Identifier: ISC */
#include <linux/blkdev.h>
#include <linux/random.h>
#include <linux/buffer_head.h>
#include <linux/mm.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>

#include "unixfs.h"

/* fs->io_state is the super_block. */
static int unixfs_io_read(struct filsys_edition *fs, void *buf, size_t n,
			  off_t off)
{
	struct super_block *sb = fs->io_state;
	uint64_t size = bdev_nr_bytes(sb->s_bdev);
	uint8_t *p = buf;

	if (off < 0 || (uint64_t)off > size || n > size - (uint64_t)off)
		return -EIO;
	while (n > 0) {
		size_t in = off & (sb->s_blocksize - 1);
		size_t take = min_t(size_t, n, sb->s_blocksize - in);
		struct buffer_head *bh;

		bh = sb_bread(sb, off >> sb->s_blocksize_bits);
		if (!bh)
			return -EIO;
		memcpy(p, bh->b_data + in, take);
		brelse(bh);
		p += take;
		off += take;
		n -= take;
	}
	return 0;
}

/* The engine orders its writes so that a crash leaves what fsck can repair;
 * each block is on the disk before the next is begun. */
static int unixfs_io_write(struct filsys_edition *fs, const void *buf, size_t n,
			   off_t off)
{
	struct super_block *sb = fs->io_state;
	uint64_t size = bdev_nr_bytes(sb->s_bdev);
	const uint8_t *p = buf;

	if (!unixfs_sb(sb)->writable)
		return -EROFS;
	if (off < 0 || (uint64_t)off > size || n > size - (uint64_t)off)
		return -EIO;
	while (n > 0) {
		size_t in = off & (sb->s_blocksize - 1);
		size_t take = min_t(size_t, n, sb->s_blocksize - in);
		struct buffer_head *bh;
		int rc;

		bh = sb_bread(sb, off >> sb->s_blocksize_bits);
		if (!bh)
			return -EIO;
		lock_buffer(bh);
		memcpy(bh->b_data + in, p, take);
		unlock_buffer(bh);
		mark_buffer_dirty(bh);
		rc = sync_dirty_buffer(bh);
		brelse(bh);
		if (rc)
			return rc;
		p += take;
		off += take;
		n -= take;
	}
	return 0;
}

const filsys_io_t unixfs_io = {
	.read = unixfs_io_read,
	.write = unixfs_io_write,
};

void *filsys_alloc(filsys_alloc_kind_t kind, size_t n, int zero)
{
	return kvmalloc(n ? n : 1, GFP_KERNEL | (zero ? __GFP_ZERO : 0));
}

void filsys_free(filsys_alloc_kind_t kind, void *p, size_t n)
{
	kvfree(p);
}

char *filsys_text(filsys_text_t which)
{
	static char text[FILSYS_TEXT_COUNT][FILSYS_TEXT_LEN];

	return text[which];
}

int64_t filsys_now(void)
{
	return ktime_get_real_seconds();
}

int64_t filsys_clock(uint32_t *nsec)
{
	struct timespec64 t;

	ktime_get_real_ts64(&t);
	*nsec = t.tv_nsec;
	return t.tv_sec;
}

uint32_t filsys_random(void)
{
	return get_random_u32();
}

int printf(const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vprintk(fmt, ap);
	va_end(ap);
	return n;
}

/* gcc makes a puts of a printf that has no arguments. */
int puts(const char *str)
{
	return printk("%s\n", str);
}

int filsys_host_attach(struct filsys_edition *fs, const char *path,
		       int readonly)
{
	return -ENODEV;
}

void filsys_host_probe_geom(filsys_geom_t *g, int edition, const char *path,
			    uint64_t offset, int slice, const char *label)
{
}

void filsys_host_detach(struct filsys_edition *fs)
{
	fs->fd = -1;
}

int filsys_host_read_at(const char *path, void *buf, size_t n, uint64_t off,
			const char **why)
{
	*why = "no host files in the kernel";
	return -ENODEV;
}

int filsys_host_lock(int fd, int readonly, uint64_t start, uint64_t len,
		     const char *path)
{
	return -ENODEV;
}

int filsys_host_fsync(int fd)
{
	return 0;
}

int filsys_dev_size(int fd, uint64_t *sz)
{
	return -ENODEV;
}

int filsys_label_bind(filsys_edition_t *fs, int slice, const char **why)
{
	if (why != NULL)
		*why = "the kernel reads the disk label itself";
	return -EOPNOTSUPP;
}

/* A mount's check repairs nothing, so there is nothing to ask. */
int filsys_query(int mode, const char *fmt, ...)
{
	return 0;
}

const char *filsys_host_strerror(int err)
{
	return "I/O error";
}
