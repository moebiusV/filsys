/* filsys.h - public API for the filsys library.
 *
 * A version-agnostic access layer for Research Unix filesystem images (PDP-7
 * through V10, plus 32V, Coherent, Xenix, 2.9/2.11BSD, System III and System V
 * R2/R4).  The on-disk backends are internal; this header is the stable surface.
 * Edition-specific details live behind the opaque `filsys_t` and the per-edition
 * ops vtable, so a backend change never reaches this API.
 *
 * SPDX-License-Identifier: ISC
 */
#ifndef FILSYS_H
#define FILSYS_H

#include "filsys_sys.h"

#include "filsys_engine.h"   /* on-disk types: filsys_inode_t, filsys_iter_t, ... */

#ifdef __cplusplus
extern "C" {
#endif

/* Size in bytes of the image backing fd: a regular file's st_size, a disk
 * device's size as its system reports it (BLKGETSIZE64 on Linux,
 * DIOCGMEDIASIZE on FreeBSD and NetBSD, DIOCGPART on DragonFly, the
 * disklabel's partition on OpenBSD, DKIOCGETBLOCKCOUNT on macOS,
 * DKIOCGMEDIAINFO on illumos), else lseek(SEEK_END).  Returns 0 with *sz
 * set, or -1 if the size can't be determined. */
int filsys_dev_size(int fd, uint64_t *sz);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Iterate the edition name table (returns NULL past the end). */
const filsys_format_t *filsys_format_nth(size_t i);
/* Resolve a canonical name or alias to a FILSYS_* selector, or -1.  Accepts a
 * leading "v"/"V" (so "v7" == "7") as the tools always have. */
int filsys_edition_by_name(const char *name);
/* Resolve the -v argument and, on failure, print "<tool>: bad edition '<arg>'".
 * Returns the FILSYS_* selector or -1.  One shared entry point so the four
 * tools report the same error. */
int filsys_parse_edition(const char *tool, const char *name);
/* The canonical edition names joined by "|", for usage strings. */
const char *filsys_editions_usage(void);

/* Autodetect the filesystem whose block 0 sits at byte `offset`.  `fd` is an
 * open read-only descriptor, `size` the image's total byte size, and `filter`
 * the edition to accept (FILSYS_UNIX = any).  Returns 0 and fills *out, or -1
 * with *why (a static description) when nothing matches.  Read-only. */
int filsys_detect(filsys_detect_t *out, int fd, uint64_t offset, uint64_t size,
                  int filter, const char **why);

/* Open an image.  Returns 0 and *out, or -errno.  uid/gid are the ownership
 * reported by filsys_stat_inode (the "mounting user").  packing selects the
 * PDP-7 word container codec ("rb09", "packed18", "rim"); NULL = the edition's
 * default, and it is ignored for byte-addressed editions. */
int filsys_open(filsys_t **out, int edition, const char *path, int readonly,
                uint64_t offset, uid_t uid, gid_t gid, const char *packing);
/* Like filsys_open, but `arch` names the CPU ("vax"/"x86" little-endian,
 * "3b2"/"68k" big-endian).  For magic-bearing editions the byte order is
 * detected from the superblock magic, so a big-endian volume opens without an
 * arch; `arch` is then checked against it.  `force` opens despite a magic word
 * that matches neither byte order (using `arch`).  On failure *errmsg (if
 * non-NULL) receives a static description of a byte-order problem, else NULL. */
int filsys_open_arch(filsys_t **out, int edition, const char *path, int readonly,
                     uint64_t offset, uid_t uid, gid_t gid, const char *packing,
                     const char *arch, int force, const filsys_geom_t *geom,
                     int no_lock, const char **errmsg);
/* Close and flush.  Returns the final sync result (0 on success, or a negative
 * errno if the last flush failed); the caller should report it and set a
 * non-zero exit status -- the final write is the one a silent failure loses
 * the most. */
int filsys_close(filsys_t *fs);
/* On a UFS volume several systems could have made, follow the ways of the one
 * named ("netbsd", as mkfs.filsys -T), before anything is written.  -EINVAL: no
 * such system, or not UFS; -EPERM: the volume's format rules it out. */
int filsys_choose_system(filsys_t *fs, const char *name);
/* How a PDP-7 file's 18-bit words are read and written as bytes: "text7",
 * the default, two 7-bit characters a word; "simh32", a word in 4 bytes,
 * little-endian; "raw18", the words packed with no gap.  The last two keep
 * every bit, and a file in them is a whole number of words.  Chosen before
 * anything is read.  -EINVAL: no such codec, or not the PDP-7. */
int filsys_choose_codec(filsys_t *fs, const char *name);
/* Flush the superblock (and pending metadata) without closing. */
int filsys_sync(filsys_t *fs);
int filsys_is_readonly(const filsys_t *fs);
int filsys_edition(const filsys_t *fs);
/* The ownership filsys_stat_inode reports for every file (the "mounting
 * user").  Permission checks compare the caller against these, not the on-disk
 * V7 uids, which are meaningless on the host. */
uid_t filsys_uid(const filsys_t *fs);
gid_t filsys_gid(const filsys_t *fs);
/* Report the owners stored in each inode (on != 0) in place of the mounting
 * user.  They are numbers of the system that wrote the disk. */
void filsys_set_disk_owners(filsys_t *fs, int on);
/* Send the volume's messages (filsys_check's report, and warnings) to `fn`,
 * a line a call, in place of stdout; NULL drops them.  What filsys_open has to
 * say is said before this can be called, and goes to stdout. */
void filsys_set_report(filsys_t *fs, filsys_report_t fn, void *arg);
/* Run the integrity check (icheck+dcheck); reports to stdout, or as
 * filsys_set_report says.  Returns 0 if clean, -1 if problems were found. */
int filsys_check(filsys_t *fs);

/* ---- inspection ---------------------------------------------------------- */

/* Resolve one path component: look up `name` in directory `ino` and return the
 * child's inode number.  This is the node-anchored core primitive; a frontend
 * resolves a path by walking it one component at a time from the root inode.
 * Returns 0, or -errno (ENOTDIR if `ino` is not a directory, ENAMETOOLONG if
 * `name` exceeds the edition's limit). */
int filsys_walk(filsys_t *fs, uint32_t ino, const char *name, uint32_t *out);

int filsys_lookup(filsys_t *fs, const char *path, uint32_t *ino,
                  filsys_inode_t *ip);
int filsys_read_inode(filsys_t *fs, uint32_t ino, filsys_inode_t *ip);
/* The root directory inode number (the start of a path walk). */
uint32_t filsys_rootino(const filsys_t *fs);
/* The longest legal filename (component) this edition stores. */
uint32_t filsys_namemax(const filsys_t *fs);
/* Is *ip a directory?  (the descriptor's per-edition type test). */
int filsys_is_dir(const filsys_t *fs, const filsys_inode_t *ip);
/* Fill plain-integer attributes from *ip: the POSIX mode (type bits +
 * permissions), the mounting-user ownership, the raw device word (major<<8 |
 * minor) for device files, the logical block size, and the allocated byte
 * count.  Returns 0, or -errno if the block count cannot be computed (an
 * unreadable indirect block); the caller should treat the stat as failed rather
 * than report a silently wrong count.  A frontend fills its own type (struct
 * stat, struct vattr) from this. */
int filsys_stat_inode(filsys_t *fs, const filsys_inode_t *ip, filsys_stat_t *st);

/* Read a directory entry-by-entry (offset-resumable).  filsys_dir_seek
 * positions at byte offset `off` (0 to start); each filsys_dir_next returns one
 * entry.  *name points into the iterator's buffer and is NOT NUL-terminated:
 * use *namlen, not strcmp.  *next_off is the resume token to hand back to
 * filsys_dir_seek.  Returns 1 (entry), 0 (end), or -errno.  Call
 * filsys_dir_release to free the iterator. */
int filsys_dir_seek(filsys_t *fs, uint32_t ino, uint64_t off, filsys_iter_t *it);
int filsys_dir_next(filsys_iter_t *it, uint32_t *ino, const char **name,
                    uint16_t *namlen, uint64_t *next_off);
int filsys_dir_release(filsys_iter_t *it);

/* ---- file data ----------------------------------------------------------- */

ssize_t filsys_read(filsys_t *fs, const char *path, void *buf, size_t size,
                    off_t off);
ssize_t filsys_write(filsys_t *fs, const char *path, const void *buf, size_t size,
                     off_t off);
/* Same, but by inode number rather than path -- lets an open descriptor stay
 * independent of the directory entry (unlink/rename of the path don't move it). */
ssize_t filsys_read_ino(filsys_t *fs, uint32_t ino, void *buf, size_t size, off_t off);
ssize_t filsys_write_ino(filsys_t *fs, uint32_t ino, const void *buf, size_t size, off_t off);
/* Stat / truncate an open inode by number, for a handle whose name was unlinked
 * while open (hard_remove): the directory entry is gone but the handle still
 * names the inode, so these bypass the path lookup that would return ENOENT. */
int filsys_stat_ino(filsys_t *fs, uint32_t ino, filsys_stat_t *st);
int filsys_truncate_ino(filsys_t *fs, uint32_t ino, off_t size);
/* Where a file's next stored data is, as lseek(2)'s SEEK_DATA: *next is the
 * first offset at or past `off` in an allocated block (`off` itself if it is in
 * one), or the file's size if there is none.  An empty indirect tree is stepped
 * over whole.  Returns 0 or -errno; -EIO is an indirect block that cannot be
 * read, and *next is then the first offset past what it covers. */
int filsys_next_data(filsys_t *fs, uint32_t ino, off_t off, off_t *next);
/* filsys_bmap_ino's *type: the mapped extent is a hole (reads back as zero) or
 * a physical run. */
enum {
    FILSYS_BMAP_HOLE   = 0,
    FILSYS_BMAP_MAPPED = 1,
};
/* Map a logical byte range [off, off+len) to a physical byte extent, in iomap's
 * shape.  *paddr / *plen are the physical address and length of the contiguous
 * run, both in bytes (OpenBSD's vop_bmap divides by DEV_BSIZE for a block
 * number); *plen is clamped to len and to where the physical mapping stops
 * being contiguous, so readahead gets the longest safe run.  Returns 0, or
 * -errno (an unreadable indirect block). */
int filsys_bmap_ino(filsys_t *fs, uint32_t ino, uint64_t off, uint64_t len,
                    uint64_t *paddr, uint64_t *plen, int *type);
/* Read a symlink's target (no trailing NUL) into buf; returns the byte count.
 * -ENOSYS if the edition predates symlinks, -EINVAL if path is not a symlink. */
ssize_t filsys_readlink(filsys_t *fs, const char *path, char *buf, size_t size);

/* ---- mutation (uid/gid are used when a new inode is created) ------------- */

int filsys_create(filsys_t *fs, const char *path, mode_t mode, uid_t uid,
                  gid_t gid, uint32_t *ino);
int filsys_mkdir(filsys_t *fs, const char *path, mode_t mode, uid_t uid,
                 gid_t gid);
/* The device word filsys_mknod() takes for a major and minor number on this
 * volume.  0, or -EINVAL where the disk cannot hold them. */
int filsys_devword(filsys_t *fs, uint32_t major, uint32_t minor, uint64_t *rdev);
/* rdev is the disk's device word, as filsys_stat_t reports. */
int filsys_mknod(filsys_t *fs, const char *path, mode_t mode, uint64_t rdev,
                 uid_t uid, gid_t gid);
/* Unlink `path`.  When the inode reaches nlink 0 it is freed, unless `defer` is
 * set, in which case it is left orphaned (mode preserved, so ialloc won't hand
 * the number back out) for a later filsys_free_ino.  defer is the FUSE
 * hard_remove pin: the frontend sets it while the inode is still open and frees
 * it on the last release. */
int filsys_unlink(filsys_t *fs, const char *path, int defer);
int filsys_rmdir(filsys_t *fs, const char *path);
int filsys_link(filsys_t *fs, const char *from, const char *to);
/* As filsys_unlink, but `defer` governs the replaced target: a file renamed
 * over while open is orphaned and left for a later filsys_free_ino. */
int filsys_rename(filsys_t *fs, const char *from, const char *to,
                  unsigned int flags, int defer);
int filsys_symlink(filsys_t *fs, const char *target, const char *linkpath);
int filsys_truncate(filsys_t *fs, const char *path, off_t size);
int filsys_chmod(filsys_t *fs, const char *path, mode_t mode);
int filsys_chown(filsys_t *fs, const char *path, uid_t uid, gid_t gid);
/* Sentinels for filsys_utimens: a frontend maps the POSIX UTIME_NOW / UTIME_OMIT
 * special nsec values onto these plain-second marks. */
enum {
    FILSYS_UTIME_NOW  = -1,  /* set this timestamp to the current time */
    FILSYS_UTIME_OMIT = -2,  /* leave this timestamp unchanged */
};
/* Set atime/mtime on `path`.  tv may be NULL (set both to now); otherwise tv[0]
 * is atime and tv[1] is mtime, each a second count since the epoch, or
 * FILSYS_UTIME_NOW / FILSYS_UTIME_OMIT.  ctime is always set to now. */
int filsys_utimens(filsys_t *fs, const char *path, const int64_t tv[2]);

/* The same with nanoseconds, and with every second count a time: what is to be
 * done with one is said in its nsec.  sec may be NULL (set both to now). */
enum {
    FILSYS_NSEC_NOW  = 1000000001,
    FILSYS_NSEC_OMIT = 1000000002,
};
int filsys_utimens_nsec(filsys_t *fs, const char *path, const int64_t sec[2],
                        const uint32_t nsec[2]);
/* The times the open volume holds, and their grain in nanoseconds. */
void filsys_time_limits(filsys_t *fs, int64_t *min, int64_t *max,
                        uint32_t *gran);
int filsys_statfs(filsys_t *fs, filsys_statfs_t *st);

/* ---- node-anchored mutation primitives ------------------------------------
 *
 * The path-taking functions above resolve a path (split + walk) and then do an
 * inode-anchored operation.  These are that operation exposed directly, for a
 * frontend (the kernel, plan9) that has already resolved the directory inode or
 * the inode number itself.  The `_ino` forms act on a single inode; the `_in`
 * forms act on a name within a directory inode. */

int filsys_chmod_ino(filsys_t *fs, uint32_t ino, mode_t mode);
int filsys_chown_ino(filsys_t *fs, uint32_t ino, uid_t uid, gid_t gid);
int filsys_utimens_ino(filsys_t *fs, uint32_t ino, const int64_t tv[2]);
int filsys_utimens_nsec_ino(filsys_t *fs, uint32_t ino, const int64_t sec[2],
                            const uint32_t nsec[2]);
ssize_t filsys_readlink_ino(filsys_t *fs, uint32_t ino, char *buf, size_t size);
/* Free an orphaned inode left behind by a deferred unlink/rename (hard_remove):
 * re-reads it and tears down its blocks and inode. */
int filsys_free_ino(filsys_t *fs, uint32_t ino);

int filsys_create_in(filsys_t *fs, uint32_t dir, const char *name, mode_t mode,
                     uid_t uid, gid_t gid, uint32_t *ino);
int filsys_mkdir_in(filsys_t *fs, uint32_t dir, const char *name, mode_t mode,
                    uid_t uid, gid_t gid);
int filsys_mknod_in(filsys_t *fs, uint32_t dir, const char *name, mode_t mode,
                    uint64_t rdev, uid_t uid, gid_t gid);
int filsys_symlink_in(filsys_t *fs, const char *target, uint32_t dir,
                      const char *name);
int filsys_unlink_in(filsys_t *fs, uint32_t dir, const char *name, int defer);
int filsys_rmdir_in(filsys_t *fs, uint32_t dir, const char *name);
int filsys_link_in(filsys_t *fs, uint32_t src_ino, uint32_t dir, const char *name);
int filsys_rename_in(filsys_t *fs, uint32_t sdir, const char *sname,
                     uint32_t tdir, const char *tname, unsigned int flags, int defer);

#ifdef __cplusplus
}
#endif

#endif /* FILSYS_H */
