/* filsys_ops.h - internal vtable for the filsys library backends.
 *
 * Each on-disk format (v1fs, v7fs, pdp7fs, ...) exposes one of these; filsys.c routes
 * every operation through it rather than a per-edition switch, so a new format
 * is one more ops table instead of a third arm of every ternary.
 *
 * The first parameter of every op is a `filsys_edition_t *` pointing at the
 * backend's own state struct; the decoded type (filsys_inode_t) is the public
 * struct from filsys.h.  The ops tables point
 * at the per-backend functions directly (the 2.1.1 fold deleted the void*-to-
 * typed adapters).
 *
 * SPDX-License-Identifier: ISC
 */
#ifndef FILSYS_OPS_H
#define FILSYS_OPS_H

#include "filsys_sys.h"   /* first: filsys.h takes its types from it */

#include "filsys.h"
#include "v7fs.h"
#include "check.h"

/* fsck check modes passed to the per-edition *_check functions.  A bitmask so
 * salvage (rebuild the free list) and preen (auto-fix the safe subset) are
 * independent knobs rather than another boolean in the signature.  YES/ASK
 * select how a repair is answered; PREEN implies YES for the safe subset. */
enum {
    FILSYS_CK_SALVAGE = 1,  /* rebuild the free list / free map */
    FILSYS_CK_PREEN   = 2,  /* auto-fix the safe subset (needs rw open) */
    FILSYS_CK_FORCE   = 4,  /* check even if the superblock is marked clean */
    FILSYS_CK_YES     = 8,  /* assume yes: auto-apply each repair (-y) */
    FILSYS_CK_ASK     = 16, /* interactive: prompt on stdin before a repair (-i) */
    FILSYS_CK_QUIET   = 32, /* suppress the always-on "clean"/summary lines */
    FILSYS_CK_SILENT  = 64, /* ask nothing and say nothing of a repair */
    FILSYS_MAXBADOK   = 10  /* bad blocks tolerated before a check aborts */
};

/* Prompt for a repair decision (BSD fsck's reply()/query()).  mode carries the
 * answer: FILSYS_CK_YES (or preen's FILSYS_CK_PREEN) auto-applies, FILSYS_CK_ASK
 * reads y/n from stdin, and anything else skips the repair.  End-of-input (a
 * non-tty stdin such as /dev/null or a closed pipe) declines rather than
 * re-prompting forever.  Returns 1 to apply the repair, 0 to skip it. */
int filsys_query(int mode, const char *fmt, ...);

/* Per-inode state tracked by the checker -- BSD fsck's flag byte.  The
 * low three bits (IN_MODEMASK) hold the inode's type; the rest are phase flags
 * set as the walk discovers them.  A state of 0 (UNALLOC) is a free inode;
 * UNKNOWN is an inode whose mode is set but whose type is not one of the five
 * recognised kinds. */
enum {
    FILSYS_IN_UNALLOC  = 0x00,  /* mode == 0: free inode */
    FILSYS_IN_UNKNOWN  = 0x01,  /* allocated, type not recognised */
    FILSYS_IN_IDIR     = 0x02,  /* directory */
    FILSYS_IN_IREG     = 0x03,  /* regular file */
    FILSYS_IN_ICHR     = 0x04,  /* character device (or multiplexed) */
    FILSYS_IN_IBLK     = 0x05,  /* block device (or multiplexed) */
    FILSYS_IN_IPIPE    = 0x06,  /* FIFO / pipe (Coherent only) */
    FILSYS_IN_IBAD     = 0x08,  /* inode has a bad or duplicate block */
    FILSYS_IN_VISITED  = 0x10,  /* reached during directory traversal */
    FILSYS_IN_UNREFDIR = 0x20,  /* unreferenced directory (orphan) */
    FILSYS_IN_CHILDDIR = 0x40,  /* directory with a parent link */
    FILSYS_IN_IFREE    = 0x80,  /* on the free-inode list */
    FILSYS_IN_MODEMASK  = 0x07,
    FILSYS_IN_ALLOCMASK = 0x06  /* any classified type (IDIR..IPIPE) */
};

/* True if the low type bits say the inode is allocated (mode != 0). */
static inline int filsys_in_allocated(uint8_t st) {
    return (st & FILSYS_IN_MODEMASK) != FILSYS_IN_UNALLOC;
}

/* Test hook: swap the byte-slice transport on an open filesystem (fault
 * injection).  Internal, not part of the public filsys.h API. */
void filsys_set_io(filsys_t *fs, const filsys_io_t *io);

/* Invariant cross-check: run the full integrity walk (block accounting, dup
 * rescan, missing-block and link-count) with the clean-flag short-circuit
 * bypassed (FILSYS_CK_FORCE) and the always-on summary chatter suppressed
 * (FILSYS_CK_QUIET).  Returns 0 if every invariant holds, -1 otherwise; the
 * report's fields (dup_blocks, missing_blocks, errors, ...) describe the
 * violations regardless.  Read-only: no salvage/preen, so it is safe on a
 * read-only open.  Internal, like filsys_set_io -- the test driver calls it
 * after each crash-prefix / property step. */
int filsys_invariants(filsys_t *fs, filsys_check_t *rep);
/* Walk the whole of an open volume, saying nothing.  *impossible counts the
 * inodes of a type this edition never wrote, *faults ranks what fsck would
 * find, then what speaks against and for the superblock as this edition reads
 * it. */
int filsys_faults(filsys_t *fs, uint64_t *impossible, uint64_t *faults);
/* The systems that may have made an open UFS volume (bits 1 <<
 * filsys_flavor_t), after walking all of it. */
unsigned filsys_systems(filsys_t *fs);

/* Right-size the free-list caches (fl.free / fl.inode) from a descriptor's
 * nicfree/nicinod instead of the fixed 946-entry worst case every mount used to
 * carry.  `desc` is the prototype descriptor: the edition's own `desc` is copied
 * in later by the backend open, so the caller passes the one it already has.
 * filsys_fl_free is NULL-safe (free(NULL) is a no-op) and pairs with it. */
int filsys_fl_alloc(filsys_edition_t *fs, const filsys_desc_t *desc);
void filsys_fl_free(filsys_edition_t *fs);

/* ---- disk labels (label.c) ----------------------------------------------- */

/* A disk label at the start of an image names its slices (partitions).  Each
 * kind (the UNIX PC volume home block, the Sun SMI label, the 2.11BSD
 * disklabel, NeXT's label, the SVR4 and Solaris x86 VTOCs, the FreeBSD, OpenBSD, NetBSD and
 * 4.4BSD disklabels, DragonFly's disklabel64, the PC MBR) is one entry in
 * label.c's table.  A slice is numbered as its label numbers it. */
enum {
    FILSYS_NSLICE     = 22,   /* most slices any known label has (NetBSD's) */
    FILSYS_SLICE_NONE = -1,   /* no slice: the flat image (or offset=) */
    FILSYS_NREMAP     = 1670  /* most bad-sector replacements: NeXT's table */
};

/* A disk label as a table: the kind, the geometry it records (0 where it
 * records none), and each slice's first sector and length in 512-byte
 * sectors of the disk, with its type (the MBR's system id, the VTOC's tag,
 * the 2.11BSD fstype; 0 for the UNIX PC, which has none).  prot_* are the
 * sectors holding the label and its tables, which no slice may write.
 * remap lists the bad sectors the disk's driver replaced: sectors bad to
 * bad+len-1 of the disk live at alt to alt+len-1, in the slices of
 * remap_mask (SVR4 does not remap its slice 0).  Sorted by bad. */
typedef struct filsys_label {
    const char *kind;
    uint32_t    cyls, heads, sects;
    int         mask;                    /* bit N: slice N present */
    uint64_t    start[FILSYS_NSLICE], size[FILSYS_NSLICE];
    uint16_t    type[FILSYS_NSLICE];
    int         nprot;
    uint64_t    prot_start[4], prot_len[4];
    int         nremap, remap_mask;
    struct { uint32_t bad, len, alt; } remap[FILSYS_NREMAP];
    int         floppy;                  /* unixpc: the home block is a floppy's */
    int         iv;                      /* unixpc: 1 + an iv description's index, 0 none */
    int         active;                  /* the MBR's active entry, 1 to 4; -1 none;
                                          * 0 no MBR (read) or not given (write) */
    int         big;                     /* read: the label is big-endian */
    uint64_t    at;                      /* read: the label's first byte on the disk */
    uint64_t    base, basesize;          /* read: the MBR partition holding it (sectors), or 0 */
    const uint8_t *boot;                 /* boot code to write, or NULL (filsys_label_write) */
    uint32_t    bootlen;                 /* its length; read: the UNIX PC loader area's */
    uint32_t    bootat;                  /* read: the UNIX PC loader's first logical block */
} filsys_label_t;

/* Every function below that reads a label takes the kind the user named
 * (`label`, or fs->label: unixpc, 3b2, smi, bsd211, next, vtoc, solaris, freebsd,
 * dragonfly, openbsd, netbsd, bsd, mbr, or "none" for no label), which
 * overrides autodetection: only that kind is read, and the BSDs named are
 * looked for in each other's MBR partitions too.  NULL: the kind is found.
 * An unknown name is -EINVAL. */

/* Make MBR entry `entry` (1 to 4) the active partition, or none (-1), in
 * the table on fd.  Only the four flag bytes change.  -ENOENT: no table, or
 * no partition in that entry. */
int filsys_label_active(int fd, int entry, const char **why);

/* Is `name` a kind of label this library reads and writes? */
int filsys_label_kind_known(const char *name);

/* The sector size of the disk under fd (512 for a file).  0, or -1 when a
 * device does not say (*sect is then 512). */
int filsys_dev_sector(int fd, uint32_t *sect);

/* pread/pwrite that a raw disk device accepts: the direct call, and when it
 * is refused (EINVAL), the same through whole sectors (filsys_dev.c). */
ssize_t filsys_pread(int fd, void *buf, size_t n, uint64_t off);
ssize_t filsys_pwrite(int fd, const void *buf, size_t n, uint64_t off);

/* The same, always through whole sectors of `ss` bytes (tested on files). */
ssize_t filsys_pread_sect(int fd, void *buf, size_t n, uint64_t off, uint32_t ss);
ssize_t filsys_pwrite_sect(int fd, const void *buf, size_t n, uint64_t off, uint32_t ss);

/* Read the label on fd into *out.  -ENOENT: none; -EINVAL with *why: damaged. */
int filsys_label_read(int fd, const char *label, filsys_label_t *out, const char **why);
/* Probe every known label kind on `fd`, storing all valid labels found into
 * out[0..max) (e.g. both freebsd and mbr on a FreeBSD-in-MBR disk).  Returns
 * the count of valid labels found. */
int filsys_label_probe_all(int fd, filsys_label_t *out, int max);
/* The labels a hybrid disk has besides its own (the MBR under a BSD label),
 * each with only the slices that start where no label before it has one.
 * Stores them in out[0..] and returns how many; `max` counts the disk's own
 * label, which is read too.  0 where the disk's label is none or damaged. */
int filsys_label_others(int fd, filsys_label_t *out, int max);

/* Write a label of kind `kind` (unixpc, 3b2, smi, bsd211, next, vtoc, solaris, freebsd,
 * dragonfly, openbsd, netbsd, bsd or mbr) on fd
 * from *spec: its geometry (needed by unixpc, recorded by the others), mask,
 * start and type of each slice; a size of 0 runs the slice to the next
 * slice's start or the end of the disk.  The slices are checked against the
 * disk and the kind's rules before anything is written; the boot code in
 * sector 0 is kept, unless spec->boot gives new boot code, which goes where
 * the kind keeps it: the UNIX PC's loader area (after the bad-block table,
 * up to the first slice), the code of an MBR's sector 0 (446 bytes, or a
 * whole boot sector with the 0x55AA signature, whose table is dropped), or
 * 2.11BSD's sector 0.  0, or -errno with *why. */
/* The UNIX PC's iv(1M) description `desc` (FDnl, seagate4051 ...: unixpc_iv.h)
 * into *spec: its geometry and slices, and spec->iv, which gives the writer
 * its name, flags and bad-block table.  0, or -ENOENT with *why. */
int filsys_label_iv(const char *desc, filsys_label_t *spec, const char **why);

/* The name of spec->iv's description, or NULL. */
const char *filsys_label_iv_name(const filsys_label_t *spec);

int filsys_label_write(int fd, const char *kind, const filsys_label_t *spec,
                       const char **why);

/* disklabel.filsys -k (label_incore_openbsd.c; not in libfilsys): make the
 * slices of *t the partitions of the OpenBSD disklabel the kernel keeps in
 * memory for the disk open read-write on fd (its raw c partition), typed for
 * edition[slice] (a FILSYS_* selector, or -1 for none found).  Slice N is
 * partition N where it can be, a slice covering the whole disk is c, the rest
 * take the free letters.  Nothing is written on the disk.  letter[slice] gets
 * each slice's partition letter ('a'...), 0 for none.  0, or -errno with
 * *why; -ENOTSUP where the system is not OpenBSD (label_incore_none.c). */
int filsys_label_incore(int fd, const filsys_label_t *t, const int *edition,
                        char letter[FILSYS_NSLICE], const char **why);

/* The slices of the label on fs->fd (read through fs->io), as a bit mask
 * (bit N = slice N present); *kind names the label.  -ENOENT if the image has
 * no label this library knows, -EINVAL (*why set) for a damaged one. */
int filsys_label_slices(filsys_edition_t *fs, const char **kind, const char **why);

/* Stack slice `slice`'s transport on fs->io (fs->fd already open).  After it,
 * fs->io offsets are bytes of the slice and fs->imgsize is its length; undo
 * with filsys_io_release.  -ENOENT: no label; else 0 or -errno with *why. */
int filsys_label_bind(filsys_edition_t *fs, int slice, const char **why);
/* Whether any of these bytes of a bound slice are the label's, which no
 * write may touch. */
int filsys_label_guards(const filsys_edition_t *fs, uint64_t off, uint64_t len);

/* Choose the slice to use on the image open on fd.  *slice in: a slice the
 * user named, or FILSYS_SLICE_NONE.  A named slice must exist.  With none
 * named and a label present, every slice is probed for a filesystem of
 * `filter` (FILSYS_UNIX = any): exactly one found is chosen; none or several
 * is an error, and *why lists them.  No label leaves *slice NONE.  0 or -errno. */
/* Which edition is the volume really?  Every one whose probe accepts it is
 * walked in full; those that would need inodes they never wrote, or that
 * check worse than the best, are dropped.  *det (from filsys_detect_slice)
 * gets the winner, and in editions[] the ones that cannot be told apart. */
int filsys_identify_disk(filsys_detect_t *det, const char *path,
                         uint64_t offset, int slice, const char *label,
                         int filter, const char *system, const char **why);
const char *filsys_detect_system_name(const filsys_detect_t *det);
int filsys_detect_pdp7_surface(filsys_detect_t *out, uint64_t *at,
                               const filsys_io_t *io, int fd, void *io_state,
                               uint64_t offset, uint64_t size);
int filsys_survey_as(filsys_detect_t *det, const char *path, uint64_t offset,
                     int slice, const char *label, int filter);
/* filsys_survey_as for any edition. */
int filsys_survey(filsys_detect_t *det, const char *path, uint64_t offset,
                  int slice, const char *label);
/* What the survey could not tell apart, on stderr: nothing when it could.
 * `how` says how to pick a system, NULL where one already was. */
void filsys_tell_alike(const filsys_detect_t *det, const char *prog,
                       const char *image, const char *how);
int filsys_label_pick(int fd, const char *label, int filter, int *slice,
                      const char **why);

/* filsys_detect on `fd`, in slice `slice` of its label (>= 0) or at byte
 * `offset` of the flat image (slice NONE).  size is the image's size. */
int filsys_detect_slice(filsys_detect_t *out, int fd, uint64_t offset,
                        uint64_t size, int slice, const char *label, int filter,
                        const char **why);

/* The detection itself, for any transport: probe what io reads (io_state and
 * imgsize as a mount binds them; fd for the file transport).  `why` may be
 * NULL, and then no message is made.  In the kernels' engine too. */
int filsys_detect_via(filsys_detect_t *out, const filsys_io_t *io, int fd,
                      void *io_state, uint64_t imgsize, uint64_t offset,
                      uint64_t size, int filter, const char **why);

/* Like filsys_detect, but reads through via->io when via is non-NULL (a bound
 * slice; offset is then ignored and size is the slice's length). */
int filsys_detect_io(filsys_detect_t *out, filsys_edition_t *via, int fd,
                     uint64_t offset, uint64_t size, int filter,
                     const char **why);

/* filsys_open_arch on slice `slice` of a labelled disk (>= 0), or the flat
 * image (FILSYS_SLICE_NONE), the label being of kind `label` (NULL: found).
 * A slice and a non-zero offset together are an error.  Not part of filsys.h. */
int filsys_open_disk(filsys_t **out, int edition, const char *path, int readonly,
                     uint64_t offset, uid_t uid, gid_t gid, const char *packing,
                     const char *arch, int force, const filsys_geom_t *geom,
                     int no_lock, const char **errmsg, int slice, const char *label);
/* filsys_open_disk on a UFS volume whose system is named (NULL: none).  The
 * name decides before the volume is judged, so that nothing is read through or
 * written without it.  -EINVAL: no such system, or not UFS; -EPERM: the
 * volume's format rules it out.  Nothing is written when it is refused. */
int filsys_open_disk_system(filsys_t **out, int edition, const char *path,
                            int readonly, uint64_t offset, uid_t uid, gid_t gid,
                            const char *packing, const char *arch, int force,
                            const filsys_geom_t *geom, int no_lock,
                            const char **errmsg, int slice, const char *label,
                            const char *system);

/* Mount on a transport the caller supplies, with no file: `io` reads and
 * writes byte offsets of the filesystem (0 is its first byte), `io_state`
 * (non-NULL) is the caller's, kept in the edition's io_state for io's
 * functions, and `size` is how many bytes the transport holds.  The engine
 * opens no file, takes no lock and never calls fsync; io->release, if set, is
 * called when the filesystem is closed (or the open fails).  This is how a
 * kernel driver mounts (docs/native-drivers.md).  0 or -errno, *errmsg as for
 * filsys_open_arch. */
/* A volume opened with no edition named, which the editions that fit would
 * write differently: it may not be remounted to write. */
int filsys_only_readonly(const filsys_t *fs);
/* Whether a file on the open volume reads differently in the editions tied. */
int filsys_tie_shows(filsys_t *fs, int tie);
/* For a tool given no edition: whether what filsys_survey left is not safe to
 * use, to write (`writing`) or at all; the reason goes to stderr. */
int filsys_refuse_tie(const filsys_detect_t *det, int writing, const char *prog,
                      const char *image);
/* Open candidate `c` of a volume read-only.  0 or -errno. */
typedef int (*filsys_opener_t)(void *ctx, filsys_t **out, const filsys_detect_t *c);
/* Which of the candidates c[0..n) (filsys_detect_all_via; reordered) of edition
 * `filter`, or any with FILSYS_UNIX, the volume is: *det, with what is still
 * tied.  0; -ENOENT for no candidate; or -ENOMEM.  `hint`: the editions (bits 1 << FILSYS_*)
 * a disk label names, preferred among readings with no more faults. */
int filsys_identify(filsys_detect_t *det, filsys_detect_t *c, int n, int filter,
                    uint64_t hint,
                    filsys_opener_t opener, void *ctx);
/* Whether what filsys_identify left is not safe to take. */
int filsys_unsafe_tie(const filsys_detect_t *det, int writing);
/* A candidate of an image of the host's, opened read-only and unlocked. */
/* UFS: the tells, after reading all of the volume.  0 or -errno. */
int filsys_marks(filsys_t *fs, char *buf, size_t n);
/* UFS: the form and whose newfs, as the volume is judged now; else NULL. */
const char *filsys_note(const filsys_t *fs);
int filsys_open_found(filsys_t **out, const filsys_detect_t *c, const char *path,
                      uint64_t offset, int slice, const char *label, uid_t uid,
                      gid_t gid);
int filsys_open_io(filsys_t **out, int edition, const filsys_io_t *io,
                   void *io_state, uint64_t size, int readonly, uid_t uid,
                   gid_t gid, const char *arch, int force, const char **errmsg);
/* filsys_open_io with a UFS system named, as filsys_open_disk_system(). */
int filsys_open_io_system(filsys_t **out, int edition, const filsys_io_t *io,
                          void *io_state, uint64_t size, int readonly, uid_t uid,
                          gid_t gid, const char *arch, int force,
                          const char **errmsg, const char *system);

/* ---- image creation ------------------------------------------------------ */

/* Options for filsys_mkfs().  Zero/NULL = the edition's default.  `boot` is a
 * pointer to a full block (bsize bytes) written at block 0, or NULL. */
/* The BSD whose marks a UFS volume carries, and whose newfs mkfs imitates.  They
 * differ in a few redundant superblock fields and in the cylinder count
 * of the last group (ffsfs.c, ffs_flavor), not in where the data lies. */
typedef enum {
    FILSYS_FLAVOR_NONE = 0,     /* not known; mkfs takes OpenBSD's for it */
    FILSYS_FLAVOR_44BSD,        /* the plain 4.4BSD form: UFS1 only */
    FILSYS_FLAVOR_OPENBSD,
    FILSYS_FLAVOR_NETBSD,
    FILSYS_FLAVOR_FREEBSD,      /* FreeBSD 5 and later */
    FILSYS_FLAVOR_FREEBSD22,    /* FreeBSD 2.2 to 4.4: UFS1 only */
    FILSYS_FLAVOR_FREEBSD45,    /* FreeBSD 4.5 to 4.11 and DragonFly: UFS1 only */
    /* made only, never judged: its volumes read as the 4.2BSD form */
    FILSYS_FLAVOR_NEXTSTEP
} filsys_flavor_t;

typedef struct {
    filsys_bno_t      blocks;    /* filesystem size in blocks (caller resolves) */
    uint32_t      bsize;     /* System V logical block size (0 = edition default) */
    const char   *packing;   /* PDP-7 word container codec name, or NULL */
    const char   *arch;      /* byte order override, or NULL */
    const filsys_geom_t *geom;  /* V8-family geometry, or NULL */
    uint16_t      m, n;      /* Coherent interleave (s_m/s_n) */
    const void   *boot;      /* boot block bytes (one block), or NULL */
    const filsys_bno_t *bad;     /* bad blocks (filesystem block numbers), put in
                              * the bad-block inode and kept off the free list */
    uint32_t      nbad;
    int           scan;      /* read every block first; add the unreadable */
    int           flavor;    /* UFS: whose newfs to imitate, a
                              * filsys_flavor_t; 0 is OpenBSD's */
    const filsys_edition_t *via;  /* a bound slice (filsys_label_bind), or
                                   * NULL: its transport, fd and length are
                                   * used, and io/fd/base are ignored */
} filsys_mkfs_opts_t;

/* Create a fresh filesystem at byte offset `base`, writing through the byte-
 * slice transport `io`.  `fd` is the backing descriptor for filsys_io_file (a
 * fault-injecting transport may still delegate to it); `base + blocks*bsize`
 * must already exist in the backing store (the caller sizes it).  Returns 0 and
 * sets *written to the byte size actually written (V1 rounds the volume up to a
 * whole word, PDP-7's RB09 geometry is fixed), or -1 with *errmsg describing the
 * failure.  Internal: the io type is not part of the public filsys.h API. */
int filsys_mkfs(int edition, const filsys_io_t *io, int fd, uint64_t base,
                const filsys_mkfs_opts_t *opts, uint64_t *written,
                const char **errmsg);

/* A UFS flavour by the name mkfs -T takes ("openbsd", "nextstep"), or 0. */
int filsys_flavor_by_name(const char *name);

/* filsys_mkfs on the image or device at `path`: at byte `base`, or in slice
 * `slice` of its label (FILSYS_SLICE_NONE: none).  A file is made if need be
 * and grown; o->blocks 0 takes the slice's or the file's size.  o is filled
 * with what was chosen.  0; or, with *why: -1 as filsys_mkfs says, or one of
 * these. */
enum {
    FILSYS_MKFS_IMAGE = -2,    /* the image: *why begins with its path */
    FILSYS_MKFS_ASKED = -3,    /* what was asked for */
};
int filsys_mkfs_image(int edition, const char *path, uint64_t base, int slice,
                      const char *label, filsys_mkfs_opts_t *o, const char **why);

/* Directory-format sub-vtable: the ops that differ with the on-disk directory
 * entry layout (fixed 16-byte V7 entries vs variable-length 2.11BSD entries vs
 * the 10-byte V1 entries).  The rest of the directory machinery (dir_lookup) is
 * shared and stays in filsys_ops.  dir_iter replaces the old whole-directory
 * dir_read: it decodes one entry into the iterator's buffer and returns 1 with
 * *ino / *name (a pointer into that buffer, NOT NUL-terminated) / *namlen /
 * *next_off, or 0 at the end, or -errno. */
struct filsys_dir_ops {
    int (*dir_iter)(filsys_iter_state_t *st, uint32_t *ino, const char **name,
                    uint16_t *namlen, uint64_t *next_off);
    int (*dir_add)(filsys_edition_t *fs, filsys_inode_t *ip, uint32_t ino, const char *name);
    int (*dir_remove)(filsys_edition_t *fs, filsys_inode_t *ip, const char *name);
    int (*dir_lookup)(filsys_edition_t *fs, filsys_inode_t *ip, const char *name, uint32_t *ino);
    /* Optional, for directories of variable records (NULL elsewhere): 1 with
     * *at the byte offset of the first malformed record, 0 if there is none,
     * or -errno.  With `fix` what follows the last good record of each
     * damaged chunk is given up. */
    int (*dir_salvage)(filsys_edition_t *fs, filsys_inode_t *ip, int fix, uint64_t *at);
};

/* Inode-format sub-vtable: the ops that differ with the on-disk inode layout
 * and address width (32-byte V6, 64-byte V7, 64-byte+32-bit-addr 2.11BSD). */
struct filsys_inode_ops {
    int  (*read_inode)(filsys_edition_t *fs, uint32_t ino, filsys_inode_t *ip);
    int  (*write_inode)(filsys_edition_t *fs, uint32_t ino, const filsys_inode_t *ip);
    int  (*bmap)(filsys_edition_t *fs, filsys_inode_t *ip, filsys_bno_t lbn, int create, filsys_bno_t *bno);
    uint8_t (*inode_state)(filsys_edition_t *fs, uint32_t ino, uint32_t mode); /* -> FILSYS_IN_* */
    /* Count of allocated filesystem blocks (data + indirect), for st_blocks.
     * A zero block address is a hole -- not allocated, not counted.  Returns 0
     * with *out set, or -errno if an indirect block could not be read (the
     * caller must not silently under-count a st_blocks total it cannot know). */
    int (*allocated_blocks)(filsys_edition_t *fs, const filsys_inode_t *ip,
                            uint64_t *out);
    /* Optional: the contents of an inode that keeps them in itself (a short
     * FFS symlink).  1 with *done = bytes read or -errno, or 0 if this inode's
     * contents are in blocks. */
    int (*inline_read)(filsys_edition_t *fs, const filsys_inode_t *ip,
                       uint8_t *buf, size_t size, off_t off, ssize_t *done);
    /* Optional: keep a new symlink's target in its inode, if it fits.  1 with
     * *done = 0 or -errno, or 0 if it goes in blocks. */
    int (*inline_write)(filsys_edition_t *fs, filsys_inode_t *ip,
                        const char *target, size_t len, int *done);
    /* Optional, for a format whose last block may be part of one (NULL
     * elsewhere): make it whole before the file changes, cut it to the size
     * afterwards, and free such a part before whole blocks are freed. */
    int (*widen_tail)(filsys_edition_t *fs, filsys_inode_t *ip);
    /* With widen_tail, for when there is no whole block to be had: make the
     * tail's parts reach `size`, which is in the same block, and set the size;
     * the new bytes are zeros.  -ENOSPC if the parts cannot be had either. */
    int (*grow_tail)(filsys_edition_t *fs, filsys_inode_t *ip, uint64_t size);
    /* What these free must not reach the maps before the inode that no longer
     * names it reaches disk: they queue it on `later`, which the caller drains
     * after writing the inode.  trim_tail takes NULL where the inode on disk
     * does not name what is cut.  free_run frees what was queued. */
    int (*trim_tail)(filsys_edition_t *fs, filsys_inode_t *ip, uint64_t held,
                     filsys_blklist_t *later);
    int (*drop_tail)(filsys_edition_t *fs, filsys_inode_t *ip, filsys_bno_t first,
                     filsys_blklist_t *later);
    int (*free_run)(filsys_edition_t *fs, filsys_bno_t bno, uint32_t n);
    /* Blocks an inode holds outside its address slots (UFS2's attributes):
     * mark them in the checker.  NULL where there are none. */
    int (*mark_extra)(filsys_edition_t *fs, const filsys_inode_t *ip,
                      filsys_chkctx_t *cx);
};

/* The checker's question (check.c's filsys_query), handed to a format's verify
 * so that the engine, which the kernels build, does not call the checker. */
typedef int filsys_ask_t(int mode, const char *fmt, ...);

struct filsys_ops {
    const char *name;
    const struct filsys_dir_ops   *dir;    /* fixed-16 | variable | v1-10byte */
    const struct filsys_inode_ops *inode;  /* 32-byte | 64-byte | 64+32bit-addr */
    uint32_t (*blocksize)(const filsys_desc_t *fs);  /* logical block size in bytes */

    /* Read-only detection: validate the superblock whose block 0 sits at byte
     * `base` (block size `bsize`) as THIS edition, reading only through `io`.
     * `fmt` is the edition descriptor (its pack4/magic/bsize/bo/sb_decode fields
     * select the layout, so one probe per backend serves all its editions).
     * Returns 1 (validated, res->class set), 2 (near-miss, res->why set), or 0
     * (not this format). */
    int (*probe)(filsys_edition_t *fmt, const filsys_io_t *io, uint64_t base,
                 int bsize, uint64_t nbytes, filsys_probe_t *res);

    /* lifecycle */
    int  (*open)(filsys_edition_t *fs, const char *path, int readonly,
                 const filsys_desc_t *proto, uint64_t offset);
    int  (*close)(filsys_edition_t *fs);   /* final flush; returns the sync result */
    int  (*sync)(filsys_edition_t *fs);
    /* Mark the superblock dirty (s_fmod) and flush.  Optional: only the V6/V7
     * formats carry an s_fmod byte; other backends leave it NULL. */
    int  (*mark_dirty)(filsys_edition_t *fs);
    /* Mark the superblock clean (s_fmod == 0) and flush.  Optional, same
     * backends as mark_dirty.  Only the mount/unmount path calls this; a fsck
     * repair must not clear s_fmod, since a partial repair leaves the image
     * inconsistent and a clean flag would make the next check skip it. */
    int  (*mark_clean)(filsys_edition_t *fs);

    /* block io */
    int  (*read_block)(filsys_edition_t *fs, filsys_bno_t bno, uint8_t *buf);
    int  (*write_block)(filsys_edition_t *fs, filsys_bno_t bno, const uint8_t *buf);

    /* data-block codec: read/write a block as `blocksize` *logical* bytes.
     * For byte-addressed editions logical == physical, so this is read_block;
     * for the word-addressed PDP-7 it is read_words + the 2-chars-per-word
     * pack/unpack (a 128-logical-byte block from a 256-byte container). */
    int  (*blk_get)(filsys_edition_t *fs, filsys_bno_t bno, uint8_t *buf);
    int  (*blk_put)(filsys_edition_t *fs, filsys_bno_t bno, const uint8_t *buf);

    /* inode allocation (block allocation is internal to bmap/itrunc) */
    int  (*ialloc)(filsys_edition_t *fs, uint32_t *ino);
    void (*ifree)(filsys_edition_t *fs, uint32_t ino);

    /* integrity check; returns -1 if problems were found */
    int  (*check)(filsys_edition_t *fs);

    /* Check-driver seams.  The shared filsys_check_common() driver (filsys.c)
     * calls these per-edition ops so the block-accounting / dup-rescan /
     * directory-walk / link-count logic lives once instead of per backend. */
    uint32_t (*maxino)(filsys_edition_t *fs);              /* last inode number */
    filsys_bno_t (*data_start)(filsys_edition_t *fs);          /* first data block */
    filsys_bno_t (*data_end)(filsys_edition_t *fs);            /* one past the last data block */
    void     (*walk_free)(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_check_t *rep);
                              /* walk the allocator, marking free blocks into cx->bmap
                               * (detecting used+free as dup), counting free_blocks */
    filsys_bno_t (*makefree)(filsys_edition_t *fs, filsys_chkctx_t *cx); /* salvage: rebuild free space */
    int      (*is_clean)(filsys_edition_t *fs);            /* 1 = superblock marked clean (fmod==0) */
    /* Optional, for a format that allocates fragments.  The checker then
     * counts in fragments.  block_units: how many the block `lbn` of `ip`
     * takes (ip NULL: a whole block).  claim_meta: mark the format's own
     * metadata, inside the data area, as used.  Such a format's makefree
     * rebuilds every free map and summary, and a repairing check runs it. */
    uint32_t (*block_units)(filsys_edition_t *fs, const filsys_inode_t *ip,
                            filsys_bno_t lbn);
    void     (*claim_meta)(filsys_edition_t *fs, filsys_chkctx_t *cx);
    /* Optional: the format's own checksums, checked before anything is
     * written and, where the check may repair, put right. */
    void     (*verify)(filsys_edition_t *fs, filsys_check_t *rep, int mode,
                       filsys_ask_t *ask);

    /* Optional: take a device word apart, for a format whose majors and minors
     * are not a byte each. */
    void     (*devnum)(const filsys_edition_t *fs, uint64_t word,
                       uint32_t *major, uint32_t *minor);
    /* The other way; -EINVAL where the disk's word cannot say it. */
    int      (*devword)(const filsys_edition_t *fs, uint32_t major,
                        uint32_t minor, uint64_t *word);

    /* fill the edition-specific statvfs totals (blocks / free / files / free) */
    void (*statfs)(filsys_edition_t *fs, filsys_statfs_t *st);

    /* largest addressable file, in bytes */
    uint64_t (*max_file)(const filsys_desc_t *fs);
};

extern const struct filsys_ops v6fs_ops;
extern const struct filsys_ops v7fs_ops;
extern const struct filsys_ops v1fs_ops;
extern const struct filsys_ops p7fs_ops;
extern const struct filsys_ops bsd211fs_ops;

/* The shared fixed-length directory ops (v7fs_dir_*), used by the V6/V7 family
 * and V1 (which differs only in dirent_size/max_namlen). */
extern const struct filsys_dir_ops dir_fixed;

/* The check-side ops shared across every edition (filsys_format.c). */
int filsys_check_op(filsys_edition_t *fs);
int filsys_is_clean(filsys_edition_t *fs);
uint64_t filsys_max_file_op(const filsys_desc_t *fs);

/* The shared integrity-check driver (check.c).  fmt is the format descriptor
 * (for rootino / cache depths / generic fields); fs is the backend state. */
int filsys_check_common(filsys_desc_t *fmt, filsys_edition_t *fs,
                        filsys_check_t *rep, int mode);

/* The fsck program itself (fsck.filsys.c), under the name `prog`: its main is
 * fsck_main.c for fsck.filsys and src/openbsd/sbin/fsck_unixfs for OpenBSD's
 * fsck(8).  Returns 0 (clean), 1 (problems, not all repaired), 2 (usage or
 * operational error) or 3 (problems, all repaired). */
int fsck_filsys(const char *prog, int argc, char **argv);

#endif /* FILSYS_OPS_H */
