/* unixfs_kern.c - the kernel's side of the engine's seams.
 *
 * The engine (sys/unixfs/engine) reaches the world only through a few seams;
 * in userspace filsys_dev.c and filsys_alloc_user.c fill them, here this file
 * does:
 *
 *   the transport (filsys_io_t): byte reads and writes of the disk through the
 *	buffer cache, in fixed UNIXFS_IOSIZE pieces;
 *   filsys_alloc/filsys_free: malloc(9), sleeping (M_WAITOK), NULL and no
 *	panic for a size the kernel will not give (M_CANFAIL);
 *   filsys_now: gettime(9);
 *   filsys_host_*, filsys_dev_size: the host's files, which a kernel mount
 *	never opens (the transport is bound before the engine sees the disk),
 *	refuse;
 *   filsys_label_bind: a disk label is the kernel's own business (the
 *	partition is already the slice), refused;
 *   filsys_check_common: fsck is not run in the kernel, refused.
 *
 * SPDX-License-Identifier: ISC */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/disklabel.h>
#include <sys/dkio.h>
#include <sys/fcntl.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/time.h>
#include <sys/vnode.h>

#include <unixfs/engine/filsys_ops.h>
#include <unixfs/unixfs.h>

/* The size of every buffer-cache read.  Always the same size for the same disk
 * block (only the disk's last piece is shorter, and always by the same amount),
 * as the buffer cache requires. */
enum { UNIXFS_IOSIZE = 4096 };

static int
unixfs_io_read(struct filsys_edition *fs, void *buf, size_t n, off_t off)
{
	struct unixfs_mount *ump = fs->io_state;
	uint8_t *p = buf;
	struct buf *bp;
	int error;

	if (off < 0 || (uint64_t)off > ump->um_size ||
	    n > ump->um_size - (uint64_t)off)
		return -EIO;
	while (n > 0) {
		uint64_t base = (uint64_t)off / UNIXFS_IOSIZE * UNIXFS_IOSIZE;
		uint64_t left = ump->um_size - base;
		size_t piece = left < UNIXFS_IOSIZE ? (size_t)left : UNIXFS_IOSIZE;
		size_t in = (size_t)((uint64_t)off - base);
		size_t take = n < piece - in ? n : piece - in;

		error = bread(ump->um_devvp, btodb(base), piece, &bp);
		if (error) {
			brelse(bp);
			return -error;
		}
		memcpy(p, (uint8_t *)bp->b_data + in, take);
		brelse(bp);
		p += take;
		off += take;
		n -= take;
	}
	return 0;
}

/* The engine orders its writes so that a crash leaves what fsck can repair;
 * bwrite(9) is synchronous, which keeps that order on the disk. */
static int
unixfs_io_write(struct filsys_edition *fs, const void *buf, size_t n, off_t off)
{
	struct unixfs_mount *ump = fs->io_state;
	const uint8_t *p = buf;
	struct buf *bp;
	int error;

	if (!ump->um_writable)
		return -EROFS;
	if (off < 0 || (uint64_t)off > ump->um_size ||
	    n > ump->um_size - (uint64_t)off)
		return -EIO;
	while (n > 0) {
		uint64_t base = (uint64_t)off / UNIXFS_IOSIZE * UNIXFS_IOSIZE;
		uint64_t left = ump->um_size - base;
		size_t piece = left < UNIXFS_IOSIZE ? (size_t)left : UNIXFS_IOSIZE;
		size_t in = (size_t)((uint64_t)off - base);
		size_t take = n < piece - in ? n : piece - in;

		error = bread(ump->um_devvp, btodb(base), piece, &bp);
		if (error) {
			brelse(bp);
			return -error;
		}
		memcpy((uint8_t *)bp->b_data + in, p, take);
		if ((error = bwrite(bp)) != 0)
			return -error;
		p += take;
		off += take;
		n -= take;
	}
	return 0;
}

const filsys_io_t unixfs_io = {
	.read = unixfs_io_read,
	.write = unixfs_io_write,
	.release = NULL,
	.span = NULL,
};

/* The disk's size in bytes, from its partition in the disk label, a whole
 * number of DEV_BSIZE sectors. */
int
unixfs_disk_size(struct vnode *devvp, struct proc *p, uint64_t *size)
{
	struct partinfo pi;
	int error;

	error = VOP_IOCTL(devvp, DIOCGPART, (caddr_t)&pi, FREAD, FSCRED, p);
	if (error)
		return error;
	*size = (uint64_t)pi.disklab->d_secsize * DL_GETPSIZE(pi.part);
	*size -= *size % DEV_BSIZE;
	return 0;
}

/* ---- the engine's seams ------------------------------------------------- */

void *
filsys_alloc(filsys_alloc_kind_t kind, size_t n, int zero)
{
	return malloc(n ? n : 1, M_TEMP,
	    M_WAITOK | M_CANFAIL | (zero ? M_ZERO : 0));
}

void
filsys_free(filsys_alloc_kind_t kind, void *p, size_t n)
{
	/* The size is not passed on: the userspace arm never checked that a free
	 * names the size of its allocation, so it is not trusted here. */
	if (p != NULL)
		free(p, M_TEMP, 0);
}

char *
filsys_text(filsys_text_t which)
{
	static char text[FILSYS_TEXT_COUNT][FILSYS_TEXT_LEN];

	return (text[which]);
}

int64_t
filsys_now(void)
{
	return gettime();
}

int64_t
filsys_clock(uint32_t *nsec)
{
	struct timespec t;

	nanotime(&t);
	*nsec = t.tv_nsec;
	return t.tv_sec;
}

uint32_t
filsys_random(void)
{
	return arc4random();
}

void
filsys_host_report(void *arg, const char *text)
{
	printf("unixfs: %s", text);
}

int
filsys_host_attach(struct filsys_edition *fs, const char *path, int readonly)
{
	return -ENODEV;
}

void
filsys_host_probe_geom(filsys_geom_t *g, int edition, const char *path,
    uint64_t offset, int slice, const char *label)
{
}

void
filsys_host_detach(struct filsys_edition *fs)
{
	fs->fd = -1;
}

int
filsys_host_read_at(const char *path, void *buf, size_t n, uint64_t off,
    const char **why)
{
	*why = "no host files in the kernel";
	return -ENODEV;
}

int
filsys_host_lock(int fd, int readonly, uint64_t start, uint64_t len,
    const char *path)
{
	return -ENODEV;
}

/* filsys_sync's flush of a host file: there is none, and the transport's
 * writes are synchronous already. */
int
filsys_host_fsync(int fd)
{
	return 0;
}

int
filsys_dev_size(int fd, uint64_t *sz)
{
	return -ENODEV;
}

int
filsys_label_bind(filsys_edition_t *fs, int slice, const char **why)
{
	if (why != NULL)
		*why = "the kernel reads the disk label itself";
	return -EOPNOTSUPP;
}

/* A mount's check repairs nothing, so there is nothing to ask. */
int
filsys_query(int mode, const char *fmt, ...)
{
	return 0;
}

const char *
filsys_host_strerror(int err)
{
	return "I/O error";
}
