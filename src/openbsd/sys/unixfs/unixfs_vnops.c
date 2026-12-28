/* unixfs_vnops.c - the vnode operations of a unixfs mount.
 *
 * Every call into the engine holds the mount's um_lock.  What the engine gives
 * back (file data, directory entries, a link's target) is copied into a kernel
 * buffer under the lock and handed to uiomove(9) after the lock is dropped: a
 * uiomove can fault, and the fault can read a page of a file on this same
 * mount, which must not find the lock held.  Writes go the other way, into a
 * buffer before the lock is taken.
 *
 * The engine does each change to the namespace whole, under the lock, looking
 * the names up again itself, so no vnode locks are needed to keep it
 * consistent; rename in particular takes none.  A file unlinked while open is
 * left as an inode with no links, and freed when its vnode goes inactive.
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
#include <sys/pool.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/unistd.h>
#include <sys/vnode.h>

#include <uvm/uvm_extern.h>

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

	.vop_abortop	= vop_generic_abortop,
	.vop_advlock	= NULL,
	.vop_bmap	= NULL,
	.vop_bwrite	= NULL,
	.vop_create	= unixfs_create,
	.vop_link	= unixfs_link,
	.vop_mknod	= unixfs_mknod,
	.vop_remove	= unixfs_remove,
	.vop_rename	= unixfs_rename,
	.vop_revoke	= NULL,
	.vop_mkdir	= unixfs_mkdir,
	.vop_rmdir	= unixfs_rmdir,
	.vop_strategy	= NULL,
	.vop_symlink	= unixfs_symlink,
	.vop_write	= unixfs_write,
	.vop_kqfilter	= NULL,
};

/* The node's attributes, read again if anything has changed since. */
static int
unixfs_refresh(struct unixfs_node *np)
{
	struct unixfs_mount *ump = np->un_ump;
	filsys_stat_t st;
	int rc = 0;

	rw_enter_write(&ump->um_lock);
	if (np->un_dead) {
		np->un_st.nlink = 0;
	} else if (np->un_gen != ump->um_gen) {
		rc = filsys_stat_ino(ump->um_fs, np->un_ino, &st);
		if (rc == 0) {
			np->un_st = st;
			np->un_gen = ump->um_gen;
		}
	}
	rw_exit_write(&ump->um_lock);
	return unixfs_errno(rc);
}

/* A component name as a string.  The engine refuses one too long for the
 * edition. */
static int
unixfs_name(struct componentname *cnp, char *name)
{
	if (cnp->cn_namelen > NAME_MAX)
		return ENAMETOOLONG;
	memcpy(name, cnp->cn_nameptr, cnp->cn_namelen);
	name[cnp->cn_namelen] = '\0';
	return 0;
}

/* The path buffer lookup asked namei to keep (SAVENAME). */
static void
unixfs_freename(struct componentname *cnp)
{
	if ((cnp->cn_flags & (HASBUF | SAVESTART)) == HASBUF)
		pool_put(&namei_pool, cnp->cn_pnbuf);
}

/* After a name was removed, with um_lock held: if the engine freed the inode,
 * its node must not be found again; returns nonzero if instead the inode is
 * left with no links, to be freed when its vnode goes inactive. */
static int
unixfs_removed(struct unixfs_mount *ump, uint32_t ino)
{
	struct unixfs_node *np;
	filsys_inode_t di;

	if (ino == 0 || filsys_read_inode(ump->um_fs, ino, &di) != 0)
		return 0;
	if (di.mode != 0)
		return di.nlink <= 0;
	mtx_enter(&ump->um_hashmtx);
	LIST_FOREACH(np, &ump->um_hashtbl[ino & ump->um_hashmask], un_hash)
		if (np->un_ino == ino)
			break;
	if (np != NULL) {
		np->un_dead = 1;
		np->un_hashed = 0;
		LIST_REMOVE(np, un_hash);
	}
	mtx_leave(&ump->um_hashmtx);
	return 0;
}

/* Free an orphan whose vnode the caller does not hold: take it and let it go,
 * and unixfs_inactive does the rest. */
static void
unixfs_reap(struct mount *mp, uint32_t ino)
{
	struct vnode *vp;

	if (unixfs_vget(mp, ino, &vp) == 0)
		vput(vp);
}

static int
unixfs_lookup_with(void *v, char *name)
{
	struct vop_lookup_args *ap = v;
	struct vnode *dvp = ap->a_dvp, *tdp;
	struct vnode **vpp = ap->a_vpp;
	struct componentname *cnp = ap->a_cnp;
	struct unixfs_node *dp = unixfs_np(dvp);
	struct unixfs_mount *ump = dp->un_ump;
	u_long nameiop = cnp->cn_nameiop, flags = cnp->cn_flags;
	int lockparent = flags & LOCKPARENT;
	int last = (flags & ISLASTCN) != 0;
	int removing = last && (nameiop == DELETE || nameiop == RENAME);
	uint32_t ino;
	int error, rc;

	*vpp = NULL;
	cnp->cn_flags &= ~PDIRUNLOCK;
	if (dvp->v_type != VDIR)
		return ENOTDIR;
	if ((error = VOP_ACCESS(dvp, VEXEC, cnp->cn_cred, cnp->cn_proc)) != 0)
		return error;
	if (removing && unixfs_rdonly(dvp))
		return EROFS;
	if (dp->un_dead)
		return ENOENT;
	if ((error = cache_lookup(dvp, vpp, cnp)) >= 0)
		return error;

	if ((error = unixfs_name(cnp, name)) != 0)
		return error;
	if (cnp->cn_namelen == 1 && name[0] == '.') {
		if (last && nameiop == RENAME)
			return EISDIR;
		vref(dvp);
		*vpp = dvp;
		return 0;
	}

	rw_enter_write(&ump->um_lock);
	rc = filsys_walk(ump->um_fs, dp->un_ino, name, &ino);
	rw_exit_write(&ump->um_lock);
	if (rc == -ENOENT) {
		if (last && (nameiop == CREATE || nameiop == RENAME)) {
			if (unixfs_rdonly(dvp))
				return EROFS;
			if ((error = VOP_ACCESS(dvp, VWRITE, cnp->cn_cred,
			    cnp->cn_proc)) != 0)
				return error;
			cnp->cn_flags |= SAVENAME;
			if (!lockparent) {
				VOP_UNLOCK(dvp);
				cnp->cn_flags |= PDIRUNLOCK;
			}
			return EJUSTRETURN;
		}
		if ((flags & MAKEENTRY) && nameiop != CREATE)
			cache_enter(dvp, NULL, cnp);
		return ENOENT;
	}
	if (rc != 0)
		return unixfs_errno(rc);

	if (removing) {
		if ((error = VOP_ACCESS(dvp, VWRITE, cnp->cn_cred,
		    cnp->cn_proc)) != 0)
			return error;
		cnp->cn_flags |= SAVENAME;
	}

	if (ino == dp->un_ino) {
		/* A directory that is its own parent (a root's ".."). */
		vref(dvp);
		*vpp = dvp;
		return 0;
	}
	if (flags & ISDOTDOT) {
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
		if (lockparent && last) {
			if ((error = vn_lock(dvp, LK_EXCLUSIVE)) != 0) {
				vput(tdp);
				return error;
			}
			cnp->cn_flags &= ~PDIRUNLOCK;
		}
	} else {
		if ((error = unixfs_vget(dvp->v_mount, ino, &tdp)) != 0)
			return error;
		/* A sticky directory: only the owner of it or of the file, or
		 * the superuser, removes a name. */
		if (removing && (dp->un_st.mode & S_ISTXT) &&
		    cnp->cn_cred->cr_uid != 0 &&
		    cnp->cn_cred->cr_uid != dp->un_st.uid &&
		    cnp->cn_cred->cr_uid != unixfs_np(tdp)->un_st.uid) {
			vput(tdp);
			return EPERM;
		}
		if (!lockparent || !last) {
			VOP_UNLOCK(dvp);
			cnp->cn_flags |= PDIRUNLOCK;
		}
	}
	*vpp = tdp;
	if (flags & MAKEENTRY)
		cache_enter(dvp, *vpp, cnp);
	return 0;
}

int
unixfs_lookup(void *v)
{
	char *name = malloc(NAME_MAX + 1, M_TEMP, M_WAITOK);
	int error = unixfs_lookup_with(v, name);

	free(name, M_TEMP, NAME_MAX + 1);
	return error;
}

/* Make `name` in dvp, of the type vap asks for (a symbolic link to `target`),
 * and return its vnode, locked.  The caller keeps dvp. */
static int
unixfs_makenode_with(char *name, struct vnode *dvp, struct vnode **vpp,
    struct componentname *cnp, struct vattr *vap, const char *target)
{
	struct unixfs_node *dp = unixfs_np(dvp);
	struct unixfs_mount *ump = dp->un_ump;
	uid_t uid = cnp->cn_cred->cr_uid;
	mode_t mode = vap->va_mode & ALLPERMS;
	uint32_t ino = 0;
	uint64_t rdev = 0;
	gid_t gid;
	int error, rc;

	*vpp = NULL;
	if ((error = unixfs_name(cnp, name)) != 0 ||
	    (error = unixfs_refresh(dp)) != 0)
		goto out;
	if (dp->un_dead) {
		error = ENOENT;
		goto out;
	}
	gid = dp->un_st.gid;		/* the directory's group, as BSD does */
	if (vap->va_type == VCHR || vap->va_type == VBLK) {
		/* The volume's own device word; it takes no lock to make. */
		rc = filsys_devword(ump->um_fs, major(vap->va_rdev),
		    minor(vap->va_rdev), &rdev);
		if (rc) {
			error = unixfs_errno(rc);
			goto out;
		}
	}

	rw_enter_write(&ump->um_lock);
	switch (vap->va_type) {
	case VREG:
		rc = filsys_create_in(ump->um_fs, dp->un_ino, name,
		    S_IFREG | mode, uid, gid, NULL);
		break;
	case VDIR:
		rc = filsys_mkdir_in(ump->um_fs, dp->un_ino, name, mode, uid,
		    gid);
		break;
	case VLNK:
		rc = filsys_symlink_in(ump->um_fs, target, dp->un_ino, name);
		break;
	case VCHR:
	case VBLK:
	case VFIFO:
		rc = filsys_mknod_in(ump->um_fs, dp->un_ino, name,
		    (vap->va_type == VCHR ? S_IFCHR :
		    vap->va_type == VBLK ? S_IFBLK : S_IFIFO) | mode,
		    rdev, uid, gid);
		break;
	default:
		rc = -EOPNOTSUPP;
		break;
	}
	if (rc == 0)
		rc = filsys_walk(ump->um_fs, dp->un_ino, name, &ino);
	/* The engine's symlink takes no owner. */
	if (rc == 0 && vap->va_type == VLNK)
		rc = filsys_chown_ino(ump->um_fs, ino, uid, gid);
	ump->um_gen++;
	rw_exit_write(&ump->um_lock);

	error = rc ? unixfs_errno(rc) : unixfs_vget(dvp->v_mount, ino, vpp);
out:
	if (error || !(cnp->cn_flags & SAVESTART))
		pool_put(&namei_pool, cnp->cn_pnbuf);
	return error;
}

static int
unixfs_makenode(struct vnode *dvp, struct vnode **vpp,
    struct componentname *cnp, struct vattr *vap, const char *target)
{
	char *name = malloc(NAME_MAX + 1, M_TEMP, M_WAITOK);
	int error = unixfs_makenode_with(name, dvp, vpp, cnp, vap, target);

	free(name, M_TEMP, NAME_MAX + 1);
	return error;
}

int
unixfs_create(void *v)
{
	struct vop_create_args *ap = v;

	return unixfs_makenode(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap,
	    NULL);
}

int
unixfs_mknod(void *v)
{
	struct vop_mknod_args *ap = v;
	int error;

	error = unixfs_makenode(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap,
	    NULL);
	if (error == 0) {
		vput(*ap->a_vpp);
		*ap->a_vpp = NULL;
	}
	return error;
}

int
unixfs_mkdir(void *v)
{
	struct vop_mkdir_args *ap = v;
	int error;

	error = unixfs_makenode(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap,
	    NULL);
	vput(ap->a_dvp);
	return error;
}

int
unixfs_symlink(void *v)
{
	struct vop_symlink_args *ap = v;
	int error;

	ap->a_vap->va_type = VLNK;
	error = unixfs_makenode(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap,
	    ap->a_target);
	vput(ap->a_dvp);
	if (error == 0)
		vput(*ap->a_vpp);
	return error;
}

static int
unixfs_link_with(void *v, char *name)
{
	struct vop_link_args *ap = v;
	struct vnode *dvp = ap->a_dvp, *vp = ap->a_vp;
	struct componentname *cnp = ap->a_cnp;
	struct unixfs_node *dp = unixfs_np(dvp), *np = unixfs_np(vp);
	struct unixfs_mount *ump = dp->un_ump;
	int error, rc;

	if (dvp == vp || vp->v_type == VDIR) {
		VOP_ABORTOP(dvp, cnp);
		vput(dvp);
		return EPERM;
	}
	if ((error = vn_lock(vp, LK_EXCLUSIVE)) != 0) {
		VOP_ABORTOP(dvp, cnp);
		vput(dvp);
		return error;
	}
	if ((error = unixfs_name(cnp, name)) == 0) {
		rw_enter_write(&ump->um_lock);
		rc = filsys_link_in(ump->um_fs, np->un_ino, dp->un_ino, name);
		ump->um_gen++;
		rw_exit_write(&ump->um_lock);
		error = unixfs_errno(rc);
	}
	unixfs_freename(cnp);
	VOP_UNLOCK(vp);
	vput(dvp);
	return error;
}

int
unixfs_link(void *v)
{
	char *name = malloc(NAME_MAX + 1, M_TEMP, M_WAITOK);
	int error = unixfs_link_with(v, name);

	free(name, M_TEMP, NAME_MAX + 1);
	return error;
}

/* VOP_REMOVE releases dvp and vp itself. */
static int
unixfs_remove_with(void *v, char *name)
{
	struct vop_remove_args *ap = v;
	struct vnode *dvp = ap->a_dvp, *vp = ap->a_vp;
	struct componentname *cnp = ap->a_cnp;
	struct unixfs_node *dp = unixfs_np(dvp), *np = unixfs_np(vp);
	struct unixfs_mount *ump = dp->un_ump;
	uint32_t ino = 0;
	int error, rc, orphan = 0;

	if (vp->v_type == VDIR) {
		error = EPERM;
		goto out;
	}
	if ((error = unixfs_name(cnp, name)) != 0)
		goto out;
	rw_enter_write(&ump->um_lock);
	rc = filsys_walk(ump->um_fs, dp->un_ino, name, &ino);
	if (rc == 0)
		rc = filsys_unlink_in(ump->um_fs, dp->un_ino, name, 1);
	if (rc == 0)
		orphan = unixfs_removed(ump, ino);
	ump->um_gen++;
	rw_exit_write(&ump->um_lock);
	error = unixfs_errno(rc);
	cache_purge(vp);
	/* Another file took the name since it was looked up. */
	if (orphan && ino != np->un_ino)
		unixfs_reap(dvp->v_mount, ino);
out:
	unixfs_freename(cnp);
	return error;
}

int
unixfs_remove(void *v)
{
	char *name = malloc(NAME_MAX + 1, M_TEMP, M_WAITOK);
	int error = unixfs_remove_with(v, name);

	free(name, M_TEMP, NAME_MAX + 1);
	return error;
}

static int
unixfs_rmdir_with(void *v, char *name)
{
	struct vop_rmdir_args *ap = v;
	struct vnode *dvp = ap->a_dvp, *vp = ap->a_vp;
	struct componentname *cnp = ap->a_cnp;
	struct unixfs_node *dp = unixfs_np(dvp);
	struct unixfs_mount *ump = dp->un_ump;
	uint32_t ino = 0;
	int error, rc;

	if ((error = unixfs_name(cnp, name)) != 0)
		goto out;
	if (strcmp(name, "..") == 0) {
		error = ENOTEMPTY;
		goto out;
	}
	rw_enter_write(&ump->um_lock);
	rc = filsys_walk(ump->um_fs, dp->un_ino, name, &ino);
	if (rc == 0)
		rc = filsys_rmdir_in(ump->um_fs, dp->un_ino, name);
	if (rc == 0)
		(void)unixfs_removed(ump, ino);
	ump->um_gen++;
	rw_exit_write(&ump->um_lock);
	error = unixfs_errno(rc);
	cache_purge(dvp);
	cache_purge(vp);
out:
	unixfs_freename(cnp);
	vput(dvp);
	vput(vp);
	return error;
}

int
unixfs_rmdir(void *v)
{
	char *name = malloc(NAME_MAX + 1, M_TEMP, M_WAITOK);
	int error = unixfs_rmdir_with(v, name);

	free(name, M_TEMP, NAME_MAX + 1);
	return error;
}

static int
unixfs_rename_with(void *v, char *from)
{
	char *to = from + NAME_MAX + 1;
	struct vop_rename_args *ap = v;
	struct vnode *fdvp = ap->a_fdvp, *fvp = ap->a_fvp;
	struct vnode *tdvp = ap->a_tdvp, *tvp = ap->a_tvp;
	struct componentname *fcnp = ap->a_fcnp, *tcnp = ap->a_tcnp;
	struct unixfs_mount *ump = unixfs_np(fdvp)->un_ump;
	uint32_t old = 0, held = 0;
	int error, rc, orphan = 0;

	if (fvp->v_mount != tdvp->v_mount ||
	    (tvp != NULL && fvp->v_mount != tvp->v_mount)) {
		error = EXDEV;
		goto release;
	}
	if ((error = unixfs_name(fcnp, from)) != 0 ||
	    (error = unixfs_name(tcnp, to)) != 0)
		goto release;
	if (tvp != NULL)
		held = unixfs_np(tvp)->un_ino;

	rw_enter_write(&ump->um_lock);
	if (filsys_walk(ump->um_fs, unixfs_np(tdvp)->un_ino, to, &old) != 0)
		old = 0;
	/* The source directory is not locked: it may have been removed, and
	 * its number given to another. */
	if (unixfs_np(fdvp)->un_dead || unixfs_np(tdvp)->un_dead)
		rc = -ENOENT;
	else
		rc = filsys_rename_in(ump->um_fs, unixfs_np(fdvp)->un_ino,
		    from, unixfs_np(tdvp)->un_ino, to, 0, 1);
	if (rc == 0 && old != unixfs_np(fvp)->un_ino)
		orphan = unixfs_removed(ump, old);
	ump->um_gen++;
	rw_exit_write(&ump->um_lock);
	error = unixfs_errno(rc);

	cache_purge(fdvp);
	cache_purge(fvp);
	cache_purge(tdvp);
	if (tvp != NULL)
		cache_purge(tvp);
release:
	/* The caller handed over: tdvp and tvp locked, all four referenced.
	 * One vnode for both (a damaged disk's entry naming its own directory)
	 * is locked once, as in dorenameat. */
	if (tvp == tdvp)
		vrele(tdvp);
	else
		vput(tdvp);
	if (tvp != NULL)
		vput(tvp);
	vrele(fdvp);
	vrele(fvp);
	if (orphan && old != held)
		unixfs_reap(ump->um_mountp, old);
	return error;
}

int
unixfs_rename(void *v)
{
	char *names = malloc(2 * (NAME_MAX + 1), M_TEMP, M_WAITOK);
	int error = unixfs_rename_with(v, names);

	free(names, M_TEMP, 2 * (NAME_MAX + 1));
	return error;
}

/* Device nodes, FIFOs and sockets on the disk are listed, stat-able and
 * made, but not opened. */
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
	int error;

	if ((ap->a_mode & VWRITE) && unixfs_rdonly(vp)) {
		switch (vp->v_type) {
		case VDIR:
		case VLNK:
		case VREG:
			return EROFS;
		default:
			break;
		}
	}
	if ((error = unixfs_refresh(np)) != 0)
		return error;
	return vaccess(vp->v_type, np->un_st.mode & ALLPERMS, np->un_st.uid,
	    np->un_st.gid, ap->a_mode, ap->a_cred);
}

int
unixfs_getattr(void *v)
{
	struct vop_getattr_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vattr *vap = ap->a_vap;
	struct unixfs_node *np = unixfs_np(vp);
	const filsys_stat_t *st = &np->un_st;
	int error;

	if ((error = unixfs_refresh(np)) != 0)
		return error;
	vap->va_type = vp->v_type;
	vap->va_mode = st->mode & ALLPERMS;
	vap->va_nlink = st->nlink;
	vap->va_uid = st->uid;
	vap->va_gid = st->gid;
	vap->va_fsid = np->un_ump->um_dev;
	vap->va_fileid = np->un_ino;
	vap->va_size = st->size;
	vap->va_blocksize = st->blksize;
	vap->va_atime.tv_sec = st->atime;
	vap->va_atime.tv_nsec = st->atime_nsec;
	vap->va_mtime.tv_sec = st->mtime;
	vap->va_mtime.tv_nsec = st->mtime_nsec;
	vap->va_ctime.tv_sec = st->ctime;
	vap->va_ctime.tv_nsec = st->ctime_nsec;
	vap->va_gen = 0;
	vap->va_flags = st->flags;
	if (vp->v_type == VCHR || vp->v_type == VBLK)
		/* Numbers OpenBSD cannot hold make NODEV, which opens
		 * nothing, not some other device's. */
		vap->va_rdev = st->rdev_major > 0xff ||
		    st->rdev_minor > 0xffffff ? NODEV :
		    makedev(st->rdev_major, st->rdev_minor);
	else
		vap->va_rdev = 0;
	vap->va_bytes = st->bytes;
	vap->va_filerev = 0;
	vap->va_vaflags = 0;
	return 0;
}

/* The rules are ufs_setattr's. */
int
unixfs_setattr(void *v)
{
	struct vop_setattr_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vattr *vap = ap->a_vap;
	struct ucred *cred = ap->a_cred;
	struct unixfs_node *np = unixfs_np(vp);
	struct unixfs_mount *ump = np->un_ump;
	const filsys_stat_t *st = &np->un_st;
	int chown, chmod, times, error, rc = 0;

	if (vap->va_type != VNON || vap->va_nlink != VNOVAL ||
	    vap->va_fsid != VNOVAL || vap->va_fileid != VNOVAL ||
	    vap->va_blocksize != VNOVAL || vap->va_rdev != VNOVAL ||
	    vap->va_gen != VNOVAL || (int)vap->va_bytes != VNOVAL)
		return EINVAL;
	if (vap->va_flags != VNOVAL)
		return EOPNOTSUPP;
	chown = vap->va_uid != (uid_t)VNOVAL || vap->va_gid != (gid_t)VNOVAL;
	chmod = vap->va_mode != (mode_t)VNOVAL;
	times = vap->va_atime.tv_nsec != VNOVAL ||
	    vap->va_mtime.tv_nsec != VNOVAL ||
	    (vap->va_vaflags & VA_UTIMES_CHANGE);
	if ((chown || chmod || times) && unixfs_rdonly(vp))
		return EROFS;
	if ((error = unixfs_refresh(np)) != 0)
		return error;
	if (np->un_dead)
		return ENOENT;

	if (vap->va_size != VNOVAL) {
		if (vp->v_type == VDIR)
			return EISDIR;
		if (vp->v_type == VREG) {
			if (unixfs_rdonly(vp))
				return EROFS;
			rw_enter_write(&ump->um_lock);
			rc = filsys_truncate_ino(ump->um_fs, np->un_ino,
			    vap->va_size);
			ump->um_gen++;
			rw_exit_write(&ump->um_lock);
			if (rc != 0)
				return unixfs_errno(rc);
			uvm_vnp_setsize(vp, vap->va_size);
			uvm_vnp_uncache(vp);
		}
	}
	if (chown) {
		uid_t uid = vap->va_uid == (uid_t)VNOVAL ? st->uid : vap->va_uid;
		gid_t gid = vap->va_gid == (gid_t)VNOVAL ? st->gid : vap->va_gid;
		mode_t mode = st->mode & ALLPERMS, clear = 0;

		if ((cred->cr_uid != st->uid || uid != st->uid ||
		    (gid != st->gid && !groupmember(gid, cred))) &&
		    !vnoperm(vp) && (error = suser_ucred(cred)))
			return error;
		if (cred->cr_uid != 0 && !vnoperm(vp)) {
			if (uid != st->uid)
				clear |= S_ISUID;
			if (gid != st->gid)
				clear |= S_ISGID;
		}
		rw_enter_write(&ump->um_lock);
		/* VNOVAL is the engine's "leave it" too, so an owner too
		 * large for the disk's own word is never written back. */
		rc = filsys_chown_ino(ump->um_fs, np->un_ino, vap->va_uid,
		    vap->va_gid);
		if (rc == 0 && (mode & clear))
			rc = filsys_chmod_ino(ump->um_fs, np->un_ino,
			    mode & ~clear);
		ump->um_gen++;
		rw_exit_write(&ump->um_lock);
		if (rc != 0)
			return unixfs_errno(rc);
		if ((error = unixfs_refresh(np)) != 0)
			return error;
	}
	if (chmod) {
		if (cred->cr_uid != st->uid && !vnoperm(vp) &&
		    (error = suser_ucred(cred)))
			return error;
		if (cred->cr_uid != 0 && !vnoperm(vp)) {
			if (vp->v_type != VDIR && (vap->va_mode & S_ISTXT))
				return EFTYPE;
			if (!groupmember(st->gid, cred) &&
			    (vap->va_mode & S_ISGID))
				return EPERM;
		}
		rw_enter_write(&ump->um_lock);
		rc = filsys_chmod_ino(ump->um_fs, np->un_ino,
		    vap->va_mode & ALLPERMS);
		ump->um_gen++;
		rw_exit_write(&ump->um_lock);
		if (rc != 0)
			return unixfs_errno(rc);
	}
	if (times) {
		int64_t tv[2];
		uint32_t ns[2];

		if (cred->cr_uid != st->uid && !vnoperm(vp) &&
		    (error = suser_ucred(cred)) &&
		    ((vap->va_vaflags & VA_UTIMES_NULL) == 0 ||
		    (error = VOP_ACCESS(vp, VWRITE, cred, ap->a_p))))
			return error;
		tv[0] = vap->va_atime.tv_sec;
		tv[1] = vap->va_mtime.tv_sec;
		ns[0] = vap->va_atime.tv_nsec == VNOVAL ? FILSYS_NSEC_OMIT :
		    vap->va_atime.tv_nsec;
		ns[1] = vap->va_mtime.tv_nsec == VNOVAL ? FILSYS_NSEC_OMIT :
		    vap->va_mtime.tv_nsec;
		rw_enter_write(&ump->um_lock);
		rc = filsys_utimens_nsec_ino(ump->um_fs, np->un_ino, tv, ns);
		ump->um_gen++;
		rw_exit_write(&ump->um_lock);
	}
	return unixfs_errno(rc);
}

int
unixfs_write(void *v)
{
	struct vop_write_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	struct unixfs_node *np = unixfs_np(vp);
	struct unixfs_mount *ump = np->un_ump;
	ssize_t overrun;
	uint64_t size;
	uint8_t *buf;
	int wrote = 0, error;

	if (vp->v_type == VDIR)
		return EISDIR;
	if (vp->v_type != VREG)
		return EOPNOTSUPP;
	if (unixfs_rdonly(vp))
		return EROFS;
	if (uio->uio_resid == 0)
		return 0;
	if ((error = unixfs_refresh(np)) != 0)
		return error;
	size = np->un_st.size;
	if (ap->a_ioflag & IO_APPEND)
		uio->uio_offset = size;
	if (uio->uio_offset < 0)
		return EINVAL;
	if ((error = vn_fsizechk(vp, uio, ap->a_ioflag, &overrun)) != 0)
		return error;

	buf = malloc(UNIXFS_READ_CHUNK, M_TEMP, M_WAITOK);
	while (error == 0 && uio->uio_resid > 0) {
		size_t n = ulmin(uio->uio_resid, UNIXFS_READ_CHUNK);
		off_t off = uio->uio_offset;
		ssize_t got;

		if ((error = uiomove(buf, n, uio)) != 0)
			break;
		rw_enter_write(&ump->um_lock);
		got = filsys_write_ino(ump->um_fs, np->un_ino, buf, n, off);
		ump->um_gen++;
		rw_exit_write(&ump->um_lock);
		if (got != (ssize_t)n) {
			/* What did not reach the disk was not written. */
			size_t lost = n - (got > 0 ? got : 0);

			uio->uio_offset -= lost;
			uio->uio_resid += lost;
			error = got < 0 ? unixfs_errno((int)got) : ENOSPC;
		}
		if (got > 0) {
			wrote = 1;
			if ((uint64_t)off + got > size) {
				size = (uint64_t)off + got;
				uvm_vnp_setsize(vp, size);
			}
		}
	}
	free(buf, M_TEMP, UNIXFS_READ_CHUNK);
	if (wrote) {
		uvm_vnp_uncache(vp);
		/* A write by another than the superuser ends a set-id file. */
		if (ap->a_cred->cr_uid != 0 && !vnoperm(vp) &&
		    (np->un_st.mode & (S_ISUID | S_ISGID))) {
			rw_enter_write(&ump->um_lock);
			(void)filsys_chmod_ino(ump->um_fs, np->un_ino,
			    np->un_st.mode & ALLPERMS & ~(S_ISUID | S_ISGID));
			ump->um_gen++;
			rw_exit_write(&ump->um_lock);
		}
	}
	uio->uio_resid += overrun;
	return error;
}

int
unixfs_read(void *v)
{
	struct vop_read_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	struct unixfs_node *np = unixfs_np(vp);
	struct unixfs_mount *ump = np->un_ump;
	uint64_t size;
	uint8_t *buf;
	int error = 0;

	if (vp->v_type == VDIR)
		return EISDIR;
	if (vp->v_type != VREG)
		return EOPNOTSUPP;
	if (uio->uio_offset < 0)
		return EINVAL;
	if ((error = unixfs_refresh(np)) != 0)
		return error;
	size = np->un_st.size;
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
	struct vop_fsync_args *ap = v;
	struct unixfs_mount *ump = unixfs_np(ap->a_vp)->un_ump;
	int rc = 0;

	rw_enter_write(&ump->um_lock);
	if (ump->um_writable)
		rc = filsys_sync(ump->um_fs);
	rw_exit_write(&ump->um_lock);
	return unixfs_errno(rc);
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
	struct dirent *d;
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
	d = malloc(sizeof(*d), M_TEMP, M_WAITOK);

	rw_enter_write(&ump->um_lock);
	if (np->un_dead) {
		/* A removed directory is empty; its number may be another
		 * directory's by now. */
		rc = 0;
		eof = 1;
	} else if ((rc = filsys_dir_seek(ump->um_fs, np->un_ino, off,
	    &it)) == 0) {
		while ((rc = filsys_dir_next(&it, &ino, &name, &namlen,
		    &next)) > 0) {
			/* A name no path could reach is not listed. */
			if (ino == 0 || namlen == 0 || namlen > NAME_MAX ||
			    memchr(name, '/', namlen) != NULL ||
			    memchr(name, '\0', namlen) != NULL) {
				off = next;
				continue;
			}
			memset(d, 0, sizeof(*d));
			d->d_fileno = ino;
			d->d_type = DT_UNKNOWN;
			d->d_namlen = namlen;
			memcpy(d->d_name, name, namlen);
			d->d_reclen = DIRENT_SIZE(d);
			d->d_off = next;
			if (used + d->d_reclen > bsz)
				break;
			memcpy(buf + used, d, d->d_reclen);
			used += d->d_reclen;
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
	free(d, M_TEMP, sizeof(*d));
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
	filsys_inode_t di;

	/* The last reference to an unlinked file: free it now.  um_fs's
	 * writability is the test, as a remount flushes before it changes. */
	if (np != NULL && np->un_hashed) {
		struct unixfs_mount *ump = np->un_ump;

		rw_enter_write(&ump->um_lock);
		if (ump->um_writable &&
		    filsys_read_inode(ump->um_fs, np->un_ino, &di) == 0 &&
		    di.mode != 0 && di.nlink <= 0) {
			if (filsys_free_ino(ump->um_fs, np->un_ino) != 0)
				printf("unixfs: inode %u not freed, run fsck\n",
				    np->un_ino);
			np->un_dead = 1;
			unixfs_hashrem(np);
			ump->um_gen++;
		}
		rw_exit_write(&ump->um_lock);
	}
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
