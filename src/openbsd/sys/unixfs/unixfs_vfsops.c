/* unixfs_vfsops.c - mount, unmount, root, statfs and the inode cache.
 *
 * Modelled on sys/isofs/udf/udf_vfsops.c (the smallest read-only file system
 * in the tree) and sys/isofs/cd9660 (the inode hash with its EEXIST retry).
 *
 * SPDX-License-Identifier: ISC */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/mutex.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/rwlock.h>
#include <sys/specdev.h>
#include <sys/vnode.h>

#include <unixfs/engine/filsys_ops.h>
#include <unixfs/unixfs.h>

enum { UNIXFS_HASHSIZE = 64 };

int	unixfs_mount(struct mount *, const char *, void *, struct nameidata *,
	    struct proc *);
int	unixfs_start(struct mount *, int, struct proc *);
int	unixfs_unmount(struct mount *, int, struct proc *);
int	unixfs_root(struct mount *, struct vnode **);
int	unixfs_quotactl(struct mount *, int, uid_t, caddr_t, struct proc *);
int	unixfs_statfs(struct mount *, struct statfs *, struct proc *);
int	unixfs_sync(struct mount *, int, int, struct ucred *, struct proc *);
int	unixfs_fhtovp(struct mount *, struct fid *, struct vnode **);
int	unixfs_vptofh(struct vnode *, struct fid *);
int	unixfs_init(struct vfsconf *);
int	unixfs_checkexp(struct mount *, struct mbuf *, int *, struct ucred **);

static int unixfs_mountfs(struct vnode *, struct mount *, int, struct proc *);

const struct vfsops unixfs_vfsops = {
	.vfs_mount	= unixfs_mount,
	.vfs_start	= unixfs_start,
	.vfs_unmount	= unixfs_unmount,
	.vfs_root	= unixfs_root,
	.vfs_quotactl	= unixfs_quotactl,
	.vfs_statfs	= unixfs_statfs,
	.vfs_sync	= unixfs_sync,
	.vfs_vget	= unixfs_vget,
	.vfs_fhtovp	= unixfs_fhtovp,
	.vfs_vptofh	= unixfs_vptofh,
	.vfs_init	= unixfs_init,
	.vfs_sysctl	= NULL,
	.vfs_checkexp	= unixfs_checkexp,
};

int
unixfs_init(struct vfsconf *vfsp)
{
	return 0;
}

int
unixfs_start(struct mount *mp, int flags, struct proc *p)
{
	return 0;
}

int
unixfs_mount(struct mount *mp, const char *path, void *data,
    struct nameidata *ndp, struct proc *p)
{
	struct unixfs_args *args = data;
	struct vnode *devvp;
	char fspec[MNAMELEN];
	char edname[16];
	int edition, error;

	/* Phase 1 is read-only. */
	if ((mp->mnt_flag & MNT_RDONLY) == 0)
		return EROFS;
	if (mp->mnt_flag & MNT_ROOTFS)
		return EOPNOTSUPP;
	/* An update keeps MNT_RDONLY set and asks for writing with
	 * MNT_WANTRDWR, which vfs_syscalls.c would turn into a read-write
	 * mount: refused.  An update to read-only has nothing to do. */
	if (mp->mnt_flag & MNT_UPDATE) {
		if (mp->mnt_flag & MNT_WANTRDWR)
			return EROFS;
		return 0;
	}

	error = copyinstr(args->edition, edname, sizeof(edname), NULL);
	if (error)
		return error;
	edition = filsys_edition_by_name(edname);
	/* "unix" (find the edition by looking) needs the probes, which read the
	 * disk by file descriptor; a later phase. */
	if (edition < 0 || edition == FILSYS_UNIX)
		return EINVAL;

	error = copyinstr(args->fspec, fspec, sizeof(fspec), NULL);
	if (error)
		return error;
	NDINIT(ndp, LOOKUP, FOLLOW, UIO_SYSSPACE, fspec, p);
	if ((error = namei(ndp)) != 0)
		return error;
	devvp = ndp->ni_vp;
	if (devvp->v_type != VBLK) {
		vrele(devvp);
		return ENOTBLK;
	}
	if (major(devvp->v_rdev) >= nblkdev) {
		vrele(devvp);
		return ENXIO;
	}
	if ((error = unixfs_mountfs(devvp, mp, edition, p)) != 0) {
		vrele(devvp);
		return error;
	}

	memset(mp->mnt_stat.f_mntonname, 0, MNAMELEN);
	strlcpy(mp->mnt_stat.f_mntonname, path, MNAMELEN);
	memset(mp->mnt_stat.f_mntfromname, 0, MNAMELEN);
	strlcpy(mp->mnt_stat.f_mntfromname, fspec, MNAMELEN);
	memset(mp->mnt_stat.f_mntfromspec, 0, MNAMELEN);
	strlcpy(mp->mnt_stat.f_mntfromspec, fspec, MNAMELEN);
	return 0;
}

static int
unixfs_mountfs(struct vnode *devvp, struct mount *mp, int edition,
    struct proc *p)
{
	struct unixfs_mount *ump;
	const char *why = NULL;
	int error, rc;

	/* One mount per disk, and nobody else using it; then drop what the
	 * buffer cache remembers of it from before. */
	if ((error = vfs_mountedon(devvp)) != 0)
		return error;
	if (vcount(devvp) > 1 && devvp != rootvp)
		return EBUSY;
	vn_lock(devvp, LK_EXCLUSIVE | LK_RETRY);
	error = vinvalbuf(devvp, V_SAVE, p->p_ucred, p, 0, INFSLP);
	VOP_UNLOCK(devvp);
	if (error)
		return error;
	if ((error = VOP_OPEN(devvp, FREAD, FSCRED, p)) != 0)
		return error;

	ump = malloc(sizeof(*ump), M_MISCFSMNT, M_WAITOK | M_ZERO);
	ump->um_mountp = mp;
	ump->um_devvp = devvp;
	ump->um_dev = devvp->v_rdev;
	rw_init(&ump->um_lock, "unixfs");
	mtx_init(&ump->um_hashmtx, IPL_NONE);

	if ((error = unixfs_disk_size(devvp, p, &ump->um_size)) != 0)
		goto bail;
	rc = filsys_open_io(&ump->um_fs, edition, &unixfs_io, ump, ump->um_size,
	    1, 0, 0, NULL, 0, &why);
	if (rc != 0) {
		if (why != NULL)
			printf("unixfs: %s\n", why);
		error = unixfs_errno(rc);
		goto bail;
	}
	ump->um_rootino = filsys_rootino(ump->um_fs);
	ump->um_hashtbl = hashinit(UNIXFS_HASHSIZE, M_MISCFSMNT, M_WAITOK,
	    &ump->um_hashmask);

	mp->mnt_data = ump;
	mp->mnt_stat.f_fsid.val[0] = devvp->v_rdev;
	mp->mnt_stat.f_fsid.val[1] = mp->mnt_vfc->vfc_typenum;
	mp->mnt_stat.f_namemax = filsys_namemax(ump->um_fs);
	/* Device nodes on the disk are listed but not opened (phase 1). */
	mp->mnt_flag |= MNT_LOCAL | MNT_NODEV;
	devvp->v_specmountpoint = mp;
	return 0;

bail:
	free(ump, M_MISCFSMNT, sizeof(*ump));
	vn_lock(devvp, LK_EXCLUSIVE | LK_RETRY);
	VOP_CLOSE(devvp, FREAD, FSCRED, p);
	VOP_UNLOCK(devvp);
	return error;
}

int
unixfs_unmount(struct mount *mp, int mntflags, struct proc *p)
{
	struct unixfs_mount *ump = unixfs_ump(mp);
	struct vnode *devvp = ump->um_devvp;
	int error, flags = 0;

	if (mntflags & MNT_FORCE)
		flags |= FORCECLOSE;
	if ((error = vflush(mp, NULL, flags)) != 0)
		return error;

	rw_enter_write(&ump->um_lock);
	filsys_close(ump->um_fs);
	ump->um_fs = NULL;
	rw_exit_write(&ump->um_lock);

	vn_lock(devvp, LK_EXCLUSIVE | LK_RETRY);
	vinvalbuf(devvp, V_SAVE, NOCRED, p, 0, INFSLP);
	(void)VOP_CLOSE(devvp, FREAD, NOCRED, p);
	VOP_UNLOCK(devvp);
	devvp->v_specmountpoint = NULL;
	vrele(devvp);

	hashfree(ump->um_hashtbl, UNIXFS_HASHSIZE, M_MISCFSMNT);
	free(ump, M_MISCFSMNT, sizeof(*ump));
	mp->mnt_data = NULL;
	mp->mnt_flag &= ~MNT_LOCAL;
	return 0;
}

int
unixfs_root(struct mount *mp, struct vnode **vpp)
{
	return unixfs_vget(mp, unixfs_ump(mp)->um_rootino, vpp);
}

int
unixfs_quotactl(struct mount *mp, int cmds, uid_t uid, caddr_t arg,
    struct proc *p)
{
	return EOPNOTSUPP;
}

int
unixfs_statfs(struct mount *mp, struct statfs *sbp, struct proc *p)
{
	struct unixfs_mount *ump = unixfs_ump(mp);
	filsys_statfs_t st;
	int rc;

	rw_enter_write(&ump->um_lock);
	rc = filsys_statfs(ump->um_fs, &st);
	rw_exit_write(&ump->um_lock);
	if (rc != 0)
		return unixfs_errno(rc);
	sbp->f_bsize = st.bsize;
	sbp->f_iosize = st.bsize;
	sbp->f_blocks = st.blocks;
	sbp->f_bfree = st.bfree;
	sbp->f_bavail = st.bavail;
	sbp->f_files = st.files;
	sbp->f_ffree = st.ffree;
	sbp->f_favail = st.ffree;
	copy_statfs_info(sbp, mp);
	return 0;
}

int
unixfs_sync(struct mount *mp, int waitfor, int stall, struct ucred *cred,
    struct proc *p)
{
	return 0;
}

/* ---- the inode cache ---------------------------------------------------- */

static struct unixfs_hashhead *
unixfs_hashhead(struct unixfs_mount *ump, uint32_t ino)
{
	return &ump->um_hashtbl[ino & ump->um_hashmask];
}

/* The vnode of inode `ino`, locked, from the cache or made now. */
int
unixfs_vget(struct mount *mp, ino_t ino, struct vnode **vpp)
{
	struct unixfs_mount *ump = unixfs_ump(mp);
	struct unixfs_node *np, *other;
	struct vnode *vp;
	filsys_inode_t di;
	filsys_stat_t st;
	u_int vpid;
	int error, rc;

	*vpp = NULL;
	if (ino == 0 || ino > UINT32_MAX)
		return ENOENT;

again:
	mtx_enter(&ump->um_hashmtx);
	LIST_FOREACH(np, unixfs_hashhead(ump, ino), un_hash) {
		if (np->un_ino != ino)
			continue;
		vp = np->un_vnode;
		vpid = vp->v_id;
		mtx_leave(&ump->um_hashmtx);
		error = vget(vp, LK_EXCLUSIVE);
		if (error == ENOENT)
			goto again;
		if (error)
			return error;
		if (vpid != vp->v_id) {
			vput(vp);
			goto again;
		}
		*vpp = vp;
		return 0;
	}
	mtx_leave(&ump->um_hashmtx);

	/* Read the inode before taking a vnode: an unreadable or free inode is
	 * refused with nothing to undo. */
	rw_enter_write(&ump->um_lock);
	rc = filsys_read_inode(ump->um_fs, (uint32_t)ino, &di);
	if (rc == 0)
		rc = filsys_stat_inode(ump->um_fs, &di, &st);
	rw_exit_write(&ump->um_lock);
	if (rc != 0)
		return unixfs_errno(rc);
	if ((st.mode & S_IFMT) == 0)
		return ENOENT;

	if ((error = getnewvnode(VT_UNIXFS, mp, &unixfs_vops, &vp)) != 0)
		return error;
	np = malloc(sizeof(*np), M_MISCFSMNT, M_WAITOK | M_ZERO);
	rrw_init_flags(&np->un_lock, "unixfsnode", RWL_DUPOK | RWL_IS_VNODE);
	np->un_vnode = vp;
	np->un_ump = ump;
	np->un_ino = (uint32_t)ino;
	np->un_st = st;
	/* The engine reports the mounting user as owner (what a FUSE mount
	 * shows); a kernel mount shows the owners on the disk. */
	np->un_uid = (uint16_t)di.uid;
	np->un_gid = (uint16_t)di.gid;
	vp->v_data = np;
	vp->v_type = IFTOVT(st.mode);
	if (np->un_ino == ump->um_rootino)
		vp->v_flag |= VROOT;
	/* Locked before it can be found in the hash, so that nobody else uses
	 * it before it is whole. */
	vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);

	/* Into the hash, unless another thread made this inode's vnode while
	 * this one slept: then this one is thrown away and that one used. */
	mtx_enter(&ump->um_hashmtx);
	LIST_FOREACH(other, unixfs_hashhead(ump, ino), un_hash)
		if (other->un_ino == ino)
			break;
	if (other != NULL) {
		mtx_leave(&ump->um_hashmtx);
		vp->v_type = VNON;
		vput(vp);
		goto again;
	}
	LIST_INSERT_HEAD(unixfs_hashhead(ump, ino), np, un_hash);
	np->un_hashed = 1;
	mtx_leave(&ump->um_hashmtx);
	*vpp = vp;
	return 0;
}

/* Called from unixfs_reclaim. */
void
unixfs_hashrem(struct unixfs_node *np)
{
	struct unixfs_mount *ump = np->un_ump;

	mtx_enter(&ump->um_hashmtx);
	if (np->un_hashed)
		LIST_REMOVE(np, un_hash);
	np->un_hashed = 0;
	mtx_leave(&ump->um_hashmtx);
}

/* ---- export (not in phase 1) -------------------------------------------- */

int
unixfs_fhtovp(struct mount *mp, struct fid *fhp, struct vnode **vpp)
{
	return EOPNOTSUPP;
}

int
unixfs_vptofh(struct vnode *vp, struct fid *fhp)
{
	return EOPNOTSUPP;
}

int
unixfs_checkexp(struct mount *mp, struct mbuf *nam, int *exflagsp,
    struct ucred **credanonp)
{
	return EACCES;
}
