/* unixfs_vnops.c - the vnode operations of a read-only unixfs mount.
 *
 * Every call into the engine holds the mount's um_lock.  What the engine gives
 * back (file data, directory entries, a link's target) is copied into a kernel
 * buffer under the lock and handed to uiomove(9) after the lock is dropped: a
 * uiomove can fault, and the fault can read a page of a file on this same
 * mount, which must not find the lock held.
 *
 * Modelled on sys/isofs/udf/udf_vnops.c; the ".." order in lookup is
 * cd9660's (unlock the directory before taking its parent).
 *
 * SPDX-License-Identifier: ISC */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/dirent.h>
#include <sys/fcntl.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/unistd.h>
#include <sys/vnode.h>

#include <unixfs/engine/filsys_ops.h>
#include <unixfs/unixfs.h>

/* The largest piece of a file read under the lock at once, and of a
 * directory listing. */
enum { UNIXFS_READ_CHUNK = MAXBSIZE, UNIXFS_DIR_CHUNK = 8192 };

const struct vops unixfs_vops = {
	.vop_lookup	= unixfs_lookup,
	.vop_open	= unixfs_open,
	.vop_close	= unixfs_close,
	.vop_access	= unixfs_access,
	.vop_getattr	= unixfs_getattr,
	.vop_setattr	= unixfs_setattr,
	.vop_read	= unixfs_read,
	.vop_ioctl	= unixfs_ioctl,
	.vop_fsync	= unixfs_fsync,
	.vop_readdir	= unixfs_readdir,
	.vop_readlink	= unixfs_readlink,
	.vop_inactive	= unixfs_inactive,
	.vop_reclaim	= unixfs_reclaim,
	.vop_lock	= unixfs_lock,
	.vop_unlock	= unixfs_unlock,
	.vop_islocked	= unixfs_islocked,
	.vop_pathconf	= unixfs_pathconf,
	.vop_print	= unixfs_print,

	/* Read-only: lookup refuses CREATE, DELETE and RENAME of a last
	 * component with EROFS, so none of these is reached. */
	.vop_abortop	= NULL,
	.vop_advlock	= NULL,
	.vop_bmap	= NULL,
	.vop_bwrite	= NULL,
	.vop_create	= NULL,
	.vop_link	= NULL,
	.vop_mknod	= NULL,
	.vop_remove	= NULL,
	.vop_rename	= NULL,
	.vop_revoke	= NULL,
	.vop_mkdir	= NULL,
	.vop_rmdir	= NULL,
	.vop_strategy	= NULL,
	.vop_symlink	= NULL,
	.vop_write	= NULL,
	.vop_kqfilter	= NULL,
};

int
unixfs_lookup(void *v)
{
	struct vop_lookup_args *ap = v;
	struct vnode *dvp = ap->a_dvp, *tdp;
	struct vnode **vpp = ap->a_vpp;
	struct componentname *cnp = ap->a_cnp;
	struct unixfs_node *dp = unixfs_np(dvp);
	struct unixfs_mount *ump = dp->un_ump;
	u_long nameiop = cnp->cn_nameiop, flags = cnp->cn_flags;
	int lockparent = flags & LOCKPARENT;
	char name[NAME_MAX + 1];
	uint32_t ino;
	int error, rc;

	*vpp = NULL;
	if (dvp->v_type != VDIR)
		return ENOTDIR;
	if ((error = VOP_ACCESS(dvp, VEXEC, cnp->cn_cred, cnp->cn_proc)) != 0)
		return error;
	if ((flags & ISLASTCN) && (nameiop == DELETE || nameiop == RENAME))
		return EROFS;
	if ((error = cache_lookup(dvp, vpp, cnp)) >= 0)
		return error;

	if (cnp->cn_namelen > NAME_MAX)
		return ENAMETOOLONG;
	memcpy(name, cnp->cn_nameptr, cnp->cn_namelen);
	name[cnp->cn_namelen] = '\0';
	if (cnp->cn_namelen == 1 && name[0] == '.') {
		vref(dvp);
		*vpp = dvp;
		return 0;
	}

	rw_enter_write(&ump->um_lock);
	rc = filsys_walk(ump->um_fs, dp->un_ino, name, &ino);
	rw_exit_write(&ump->um_lock);
	if (rc == -ENOENT) {
		if ((flags & ISLASTCN) && nameiop == CREATE)
			return EROFS;
		if ((flags & MAKEENTRY) && nameiop != CREATE)
			cache_enter(dvp, NULL, cnp);
		return ENOENT;
	}
	if (rc != 0)
		return unixfs_errno(rc);

	if (ino == dp->un_ino) {
		/* A directory that is its own parent (a root's ".."). */
		vref(dvp);
		*vpp = dvp;
	} else if (flags & ISDOTDOT) {
		/* The parent is locked after the child everywhere else, so the
		 * child (dvp) is let go before the parent is taken. */
		VOP_UNLOCK(dvp);
		cnp->cn_flags |= PDIRUNLOCK;
		error = unixfs_vget(dvp->v_mount, ino, &tdp);
		if (error) {
			if (vn_lock(dvp, LK_EXCLUSIVE | LK_RETRY) == 0)
				cnp->cn_flags &= ~PDIRUNLOCK;
			return error;
		}
		if (lockparent && (flags & ISLASTCN)) {
			if ((error = vn_lock(dvp, LK_EXCLUSIVE)) != 0) {
				vput(tdp);
				return error;
			}
			cnp->cn_flags &= ~PDIRUNLOCK;
		}
		*vpp = tdp;
	} else {
		if ((error = unixfs_vget(dvp->v_mount, ino, &tdp)) != 0)
			return error;
		if (!lockparent || !(flags & ISLASTCN)) {
			VOP_UNLOCK(dvp);
			cnp->cn_flags |= PDIRUNLOCK;
		}
		*vpp = tdp;
	}
	if (flags & MAKEENTRY)
		cache_enter(dvp, *vpp, cnp);
	return 0;
}

/* Device nodes, FIFOs and sockets on the disk are listed and stat-able but
 * not opened in phase 1. */
int
unixfs_open(void *v)
{
	struct vop_open_args *ap = v;

	switch (ap->a_vp->v_type) {
	case VREG:
	case VDIR:
	case VLNK:
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

int
unixfs_close(void *v)
{
	return 0;
}

int
unixfs_access(void *v)
{
	struct vop_access_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct unixfs_node *np = unixfs_np(vp);

	if (ap->a_mode & VWRITE) {
		switch (vp->v_type) {
		case VDIR:
		case VLNK:
		case VREG:
			return EROFS;
		default:
			break;
		}
	}
	return vaccess(vp->v_type, np->un_st.mode & ALLPERMS, np->un_uid,
	    np->un_gid, ap->a_mode, ap->a_cred);
}

int
unixfs_getattr(void *v)
{
	struct vop_getattr_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vattr *vap = ap->a_vap;
	struct unixfs_node *np = unixfs_np(vp);
	const filsys_stat_t *st = &np->un_st;

	vap->va_type = vp->v_type;
	vap->va_mode = st->mode & ALLPERMS;
	vap->va_nlink = st->nlink;
	vap->va_uid = np->un_uid;
	vap->va_gid = np->un_gid;
	vap->va_fsid = np->un_ump->um_dev;
	vap->va_fileid = np->un_ino;
	vap->va_size = st->size;
	vap->va_blocksize = st->blksize;
	vap->va_atime.tv_sec = st->atime;
	vap->va_atime.tv_nsec = 0;
	vap->va_mtime.tv_sec = st->mtime;
	vap->va_mtime.tv_nsec = 0;
	vap->va_ctime.tv_sec = st->ctime;
	vap->va_ctime.tv_nsec = 0;
	vap->va_gen = 0;
	vap->va_flags = 0;
	/* The disk's device word is major<<8 | minor. */
	if (vp->v_type == VCHR || vp->v_type == VBLK)
		vap->va_rdev = makedev((st->rdev >> 8) & 0xff, st->rdev & 0xff);
	else
		vap->va_rdev = 0;
	vap->va_bytes = st->bytes;
	vap->va_filerev = 0;
	vap->va_vaflags = 0;
	return 0;
}

int
unixfs_setattr(void *v)
{
	return EROFS;
}

int
unixfs_read(void *v)
{
	struct vop_read_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	struct unixfs_node *np = unixfs_np(vp);
	struct unixfs_mount *ump = np->un_ump;
	uint64_t size = np->un_st.size;
	uint8_t *buf;
	int error = 0;

	if (vp->v_type == VDIR)
		return EISDIR;
	if (vp->v_type != VREG)
		return EOPNOTSUPP;
	if (uio->uio_offset < 0)
		return EINVAL;
	if (uio->uio_resid == 0 || (uint64_t)uio->uio_offset >= size)
		return 0;

	buf = malloc(UNIXFS_READ_CHUNK, M_TEMP, M_WAITOK);
	while (uio->uio_resid > 0 && (uint64_t)uio->uio_offset < size) {
		size_t n = ulmin(uio->uio_resid, UNIXFS_READ_CHUNK);
		ssize_t got;

		if (n > size - (uint64_t)uio->uio_offset)
			n = size - (uint64_t)uio->uio_offset;
		rw_enter_write(&ump->um_lock);
		got = filsys_read_ino(ump->um_fs, np->un_ino, buf, n,
		    uio->uio_offset);
		rw_exit_write(&ump->um_lock);
		if (got < 0) {
			error = unixfs_errno((int)got);
			break;
		}
		if (got == 0)
			break;
		if ((error = uiomove(buf, (size_t)got, uio)) != 0)
			break;
	}
	free(buf, M_TEMP, UNIXFS_READ_CHUNK);
	return error;
}

int
unixfs_ioctl(void *v)
{
	return ENOTTY;
}

int
unixfs_fsync(void *v)
{
	return 0;
}

/* The directory is read from uio_offset, which is the engine's resume token
 * (filsys_dir_seek); each entry's d_off is the token after it. */
int
unixfs_readdir(void *v)
{
	struct vop_readdir_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	struct unixfs_node *np = unixfs_np(vp);
	struct unixfs_mount *ump = np->un_ump;
	struct dirent d;
	filsys_iter_t it;
	uint8_t *buf;
	size_t bsz, used = 0;
	uint64_t off, next;
	const char *name;
	uint16_t namlen;
	uint32_t ino;
	int eof = 0, error = 0, rc;

	if (vp->v_type != VDIR)
		return ENOTDIR;
	if (uio->uio_offset < 0)
		return EINVAL;
	off = (uint64_t)uio->uio_offset;
	bsz = ulmin(uio->uio_resid, UNIXFS_DIR_CHUNK);
	buf = malloc(bsz ? bsz : 1, M_TEMP, M_WAITOK);

	rw_enter_write(&ump->um_lock);
	rc = filsys_dir_seek(ump->um_fs, np->un_ino, off, &it);
	if (rc == 0) {
		while ((rc = filsys_dir_next(&it, &ino, &name, &namlen,
		    &next)) > 0) {
			/* A name no path could reach is not listed. */
			if (ino == 0 || namlen == 0 || namlen > NAME_MAX ||
			    memchr(name, '/', namlen) != NULL ||
			    memchr(name, '\0', namlen) != NULL) {
				off = next;
				continue;
			}
			memset(&d, 0, sizeof(d));
			d.d_fileno = ino;
			d.d_type = DT_UNKNOWN;
			d.d_namlen = namlen;
			memcpy(d.d_name, name, namlen);
			d.d_reclen = DIRENT_SIZE(&d);
			d.d_off = next;
			if (used + d.d_reclen > bsz)
				break;
			memcpy(buf + used, &d, d.d_reclen);
			used += d.d_reclen;
			off = next;
		}
		if (rc == 0)
			eof = 1;
		if (rc > 0)
			rc = 0;
		filsys_dir_release(&it);
	}
	rw_exit_write(&ump->um_lock);

	if (rc < 0)
		error = unixfs_errno(rc);
	else if (used == 0 && !eof)
		error = EINVAL;		/* too small for one entry */
	if (error == 0 && used > 0)
		error = uiomove(buf, used, uio);
	if (error == 0)
		uio->uio_offset = off;
	free(buf, M_TEMP, bsz ? bsz : 1);
	*ap->a_eofflag = eof;
	return error;
}

int
unixfs_readlink(void *v)
{
	struct vop_readlink_args *ap = v;
	struct unixfs_node *np = unixfs_np(ap->a_vp);
	struct unixfs_mount *ump = np->un_ump;
	char *buf;
	ssize_t n;
	int error;

	buf = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	rw_enter_write(&ump->um_lock);
	n = filsys_readlink_ino(ump->um_fs, np->un_ino, buf, MAXPATHLEN);
	rw_exit_write(&ump->um_lock);
	if (n < 0)
		error = unixfs_errno((int)n);
	else
		error = uiomove(buf, (size_t)n, ap->a_uio);
	free(buf, M_TEMP, MAXPATHLEN);
	return error;
}

int
unixfs_inactive(void *v)
{
	struct vop_inactive_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct unixfs_node *np = unixfs_np(vp);

	VOP_UNLOCK(vp);
	/* A vnode that lost the race in unixfs_vget is of no further use. */
	if (np == NULL || !np->un_hashed)
		vrecycle(vp, ap->a_p);
	return 0;
}

int
unixfs_reclaim(void *v)
{
	struct vop_reclaim_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct unixfs_node *np = unixfs_np(vp);

	if (np == NULL)
		return 0;
	unixfs_hashrem(np);
	cache_purge(vp);
	free(np, M_MISCFSMNT, sizeof(*np));
	vp->v_data = NULL;
	return 0;
}

int
unixfs_lock(void *v)
{
	struct vop_lock_args *ap = v;

	return rrw_enter(&unixfs_np(ap->a_vp)->un_lock, ap->a_flags & LK_RWFLAGS);
}

int
unixfs_unlock(void *v)
{
	struct vop_unlock_args *ap = v;

	rrw_exit(&unixfs_np(ap->a_vp)->un_lock);
	return 0;
}

int
unixfs_islocked(void *v)
{
	struct vop_islocked_args *ap = v;

	return rrw_status(&unixfs_np(ap->a_vp)->un_lock);
}

int
unixfs_pathconf(void *v)
{
	struct vop_pathconf_args *ap = v;
	struct unixfs_node *np = unixfs_np(ap->a_vp);

	switch (ap->a_name) {
	case _PC_LINK_MAX:
		*ap->a_retval = 32767;		/* a signed 16-bit link count */
		return 0;
	case _PC_NAME_MAX:
		*ap->a_retval = filsys_namemax(np->un_ump->um_fs);
		return 0;
	case _PC_CHOWN_RESTRICTED:
		*ap->a_retval = 1;
		return 0;
	case _PC_NO_TRUNC:
		*ap->a_retval = 1;
		return 0;
	case _PC_TIMESTAMP_RESOLUTION:
		*ap->a_retval = 1000000000;	/* whole seconds */
		return 0;
	default:
		return EINVAL;
	}
}

int
unixfs_print(void *v)
{
	struct vop_print_args *ap = v;

	printf("tag VT_UNIXFS, ino %u\n", unixfs_np(ap->a_vp)->un_ino);
	return 0;
}
