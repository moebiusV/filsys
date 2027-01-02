/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* filsys_common.h - the version-agnostic engine types: byte transport, probe
 * result, format descriptor and per-mount runtime state, shared by every
 * on-disk format backend (V1 through V10, PDP-7, BSD, System V).
 *
 * This is the "one authoritative descriptor" half of the split: the descriptor
 * and the state that embeds it live here, below the V7-family disk-layout
 * constants (which stay in v7fs.h).  A backend header (v7fs.h, v1fs.h,
 * pdp7fs.h) includes this and adds its own on-disk layout.
 */
#ifndef FILSYS_COMMON_H
#define FILSYS_COMMON_H

#include "filsys_sys.h"

#include "filsys_engine.h"  /* on-disk types: filsys_inode_t, filsys_iter_t, ... */
#include "byteorder.h"    /* byte_order_ops_t, bo_* */
#include "check.h"        /* filsys_check_t, alloc_ops_t, bitmap_state, ... */

struct filsys_ops;       /* forward: the per-backend vtable (see filsys_ops.h) */
struct word_codec;       /* forward: PDP-7's 18-bit-word container codec (pdp7fs.h) */
typedef struct p7_data_codec p7_data_codec_t;   /* and its file data codecs */
struct filsys_edition;   /* forward: the per-mount state (defined below) */

/* Engine-wide bounds the in-core types are sized by.  The names keep the V7/V8
 * prefix they inherited (they were the largest member of each format's cache
 * depth).  V7_NICINOD is the on-disk s_inode[] size (every edition stores 100);
 * V8_NICFREE_LARGE is the deepest per-edition free-block cache (V9). */
enum {
    V7_MAXBSIZE      = 8192,  /* the V7 family's largest block (V9's); its codecs'
                               * buffers, and the least filsys_bufsize gives */
    V7_NICINOD       = 100,   /* free-inode cache depth, and the on-disk s_inode[] size */
    V8_NICFREE_LARGE = 946,   /* deepest free-block cache (V9's 8K superblock) */
};

/* Raw byte-slice transport: read/write exactly `n` bytes at absolute image
 * offset `off`.  filsys_io_file is the default (pread/pwrite on fs->fd); a test
 * backend can swap fs->io for a fault-injecting implementation, which is how the
 * mutator/fsck regression suite drives block I/O failures without touching the
 * format code.  read/write return 0 on a full transfer, -EIO on a short one. */
typedef struct filsys_io {
    int (*read)(struct filsys_edition *fs, void *buf, size_t n, off_t off);
    int (*write)(struct filsys_edition *fs, const void *buf, size_t n, off_t off);
    /* Optional, for a transport stacked on another (a slice of a labelled disk,
     * label.c): `release` frees fs->io_state and puts the inner transport back;
     * `span` gives the physical bytes of the image it covers, for the image
     * lock.  NULL for a plain file. */
    void (*release)(struct filsys_edition *fs);
    int (*span)(const struct filsys_edition *fs, uint64_t *off, uint64_t *len);
} filsys_io_t;

extern const filsys_io_t filsys_io_file;

/* ---- the host's image files ---------------------------------------------
 * Everything the engine does with a file of the host goes through these seven,
 * defined in filsys_dev.c.  A kernel build has no such files: it mounts only
 * through filsys_open_io, and its own definitions of these refuse (-ENODEV). */

/* Open the image at `path` for fs: fs->fd and the file transport.  0 or -errno. */
int filsys_host_attach(struct filsys_edition *fs, const char *path, int readonly);
/* What error number `err` means, for the checker's report. */
const char *filsys_host_strerror(int err);
/* Close fs's image file, if one is open (fs->fd becomes -1). */
void filsys_host_detach(struct filsys_edition *fs);
/* Read n bytes at byte off of the image at path.  0; or -errno, *why then
 * saying why it could not be opened (NULL for a short read). */
int filsys_host_read_at(const char *path, void *buf, size_t n, uint64_t off,
                        const char **why);
/* Take (read-write) or test (read-only) the advisory lock on bytes start..
 * start+len of the image open on fd, warning on stderr; 0 or -EBUSY. */
int filsys_host_lock(int fd, int readonly, uint64_t start, uint64_t len,
                     const char *path);
/* Push the image open on fd to its device.  0 or -errno. */
int filsys_host_fsync(int fd);
/* Where a volume's messages go when none was chosen: stdout for a program,
 * the system log in a kernel.  `arg` is not used. */
void filsys_host_report(void *arg, const char *text);
/* Fill the V8 family's unset geometry in *g from the volume in the image at
 * path, when it holds this edition (filsys_geom_fill). */
void filsys_host_probe_geom(filsys_geom_t *g, int edition, const char *path,
                            uint64_t offset, int slice, const char *label);

/* What a probe can tell a volume to be: editions it cannot tell apart share a
 * class.  filsys_detect.c has a row for each, with its name and editions. */
typedef enum {
    FILSYS_CLASS_NONE,
    FILSYS_CLASS_V1, FILSYS_CLASS_V6, FILSYS_CLASS_V7, FILSYS_CLASS_32V,
    FILSYS_CLASS_COHERENT, FILSYS_CLASS_XENIX, FILSYS_CLASS_BSD41,
    FILSYS_CLASS_BSD29, FILSYS_CLASS_BSD211, FILSYS_CLASS_BSD29_211,
    FILSYS_CLASS_SVR2, FILSYS_CLASS_SVR4, FILSYS_CLASS_AFS,
    FILSYS_CLASS_V8_1K, FILSYS_CLASS_V8_4K, FILSYS_CLASS_V9,
    FILSYS_CLASS_V10_BIGMAP, FILSYS_CLASS_V8_DAMAGED,
    FILSYS_CLASS_UFS1, FILSYS_CLASS_UFS2, FILSYS_CLASS_PDP7,
    FILSYS_CLASS_RETROBSD,
    FILSYS_CLASSES
} filsys_class_t;

/* Result of a read-only superblock probe (the edition vtable's `probe` method).
 * `id` is the class the probe matched and `class` its name ("v7 (sysvr1) or
 * sysiii", "v8 or v10, bs=1024", ...), both set by filsys_probe_class(); the
 * resolver (filsys_detect) maps the class to a FILSYS_* edition + geometry.  isize/fsize/segs/why feed findfs's report:
 * why is set on a near-miss, NULL on a validated hit. */
typedef struct {
    filsys_class_t id;      /* the class, FILSYS_CLASS_NONE = not this format */
    const char *class;      /* its name, or NULL */
    uint32_t    blocksize;  /* detected block size */
    int         freemap;    /* FILSYS_FREEMAP_* or -1 (V8-family only) */
    const char *byteorder;  /* "le"/"be"/"me", or NULL = edition default */
    const char *arch;       /* arch override needed to open this reading, or NULL */
    const char *packing;    /* PDP-7 word container codec name, or NULL */
    const char *note;       /* prose geometry note (findfs report), or NULL */
    int         bitmap;     /* 1 = free space is a bitmap (no chain), 0 = free list */
    uint32_t    isize;      /* i-list size in blocks (findfs report) */
    filsys_bno_t    fsize;      /* volume size in blocks (findfs report) */
    uint32_t    segs;       /* free-list segments followed (findfs report) */
    const char *why;        /* near-miss rejection reason, or NULL */
    uint64_t    base;       /* matched fs-start byte (PDP-7 surface; 0 elsewhere) */
    filsys_probe_conf_t conf; /* how confident this match is (MAGIC/STRUCTURAL/...) */
    char        marks[352];   /* UFS: the tells that named the flavour, as text */
    uint8_t     systems;      /* UFS: who may have made it, FLM bits */
    int         readonly;     /* 1 = it can be read, and is not written */
} filsys_probe_t;

void filsys_probe_class(filsys_probe_t *res, filsys_class_t id);

/* The decoded inode is the public filsys type (no per-backend copy, so the ops
 * table needs no type-punning cast).  The "v7_" prefix is historical: every
 * backend decodes into these. */
typedef filsys_inode_t  v7_inode_t;

/* In-core free-list allocator state (V6/V7/BSD211; the PDP-7 keeps its own
 * on-disk head, V1 a bitmap).  This was the free-list cache living directly in
 * filsys_edition_t; it moves here so the generic descriptor no longer carries
 * one allocator's runtime state.  free/inode are right-sized at mount from the
 * descriptor's nicfree/nicinod (filsys_fl_alloc), not the 946-entry worst case
 * every mount used to carry inline. */
typedef struct {
    uint16_t nfree;
    uint16_t ninode;
    filsys_bno_t *free;                  /* desc.nicfree entries (heap, at mount) */
    uint32_t *inode;                 /* desc.nicinod entries (heap, at mount) */
    filsys_bno_t tfree;                  /* total free blocks (s_tfree) */
    filsys_bno_t disk_tfree;             /* s_tfree and s_tinode as read, */
    uint32_t disk_tinode;                /* 0 where the edition has none */
    uint32_t disk_time;                  /* s_time as read */
    uint8_t has_totals;                  /* those three were read */
    uint8_t broken_name;                 /* s_fname is not where one starts */
    uint32_t tinode;                 /* total free inodes (s_tinode) */
} freelist_state;

extern const alloc_ops_t freelist_alloc_ops;
extern const alloc_ops_t v8_bitmap_alloc_ops;

/* The Fast File System's part of a mount, from its superblock (ffsfs.c). */
typedef struct {
    uint32_t fsize, frag;       /* fragment bytes; fragments in a block */
    uint32_t sblkno, iblkno;    /* fragments into a cylinder group */
    uint32_t cgoffset, cgmask;  /* the group's metadata is staggered by these */
    uint32_t ncg, ipg, fpg;     /* groups; inodes and fragments in each */
    uint32_t inopb;             /* inodes in a block */
    uint32_t maxsymlinklen;     /* a shorter symlink is held in its inode */
    uint32_t minfree;           /* percent reserved */
    uint64_t dsize;             /* data fragments */
    uint64_t nbfree, nifree, nffree;   /* free blocks, inodes and fragments */
    uint64_t time;
    uint8_t  ufs2;              /* UFS2: 64-bit addresses, 256-byte inodes */
    uint32_t sbloc;             /* byte offset of the superblock */
    uint32_t dinosize;          /* bytes in an on-disk inode */
    uint8_t  newfmt;            /* 4.4BSD inodes and directory entries */
    uint16_t dirblk;            /* DIRBLKSIZ: no entry crosses one */
    uint8_t devshift;           /* di_blocks counts units of 512 << this */
    /* Solaris's log: the fragment of its extent block (0: no log), and
     * fs_fsbtodb, which turns the sectors it names into fragments */
    filsys_bno_t sunlog;
    uint8_t fsbtodb;
    uint8_t solaris;            /* Solaris wrote it (ffs_solaris) */
    /* writing: */
    uint32_t cblkno, dblkno, cgsize, cssize, contigsumsize;
    /* 4.2BSD's cylinder groups, and the disk geometry their tables of free
     * blocks by cylinder and rotational position follow */
    uint8_t  oldcg;
    uint32_t cpg, nspf, spc, nsect, npsect, interleave, trackskew;
    filsys_bno_t csaddr;        /* fragment of the summary area */
    uint64_t ndir;
    uint32_t rotor, irotor;     /* the groups last allocated from */
    uint8_t  *sb;               /* the superblock's sectors */
    uint8_t  *cs;               /* the summary area, as on disk */
    uint8_t  dirty;             /* the summaries need writing */
    /* whose volume it is (ffsfs.c, ffs_classify): a filsys_flavor_t, and what
     * the classifier read outside the superblock; -1 where it could not */
    uint8_t  flavor;
    uint8_t  format;            /* the systems whose format it is (FLM_*): writing */
    int32_t  last_ncyl;         /* cylinders the last group's header counts */
    int32_t  cg0_clusters;      /* cluster blocks group 0's header counts */
    int32_t  root_marks;        /* what the root inode and directory tell */
    int32_t  gens, gens_high;   /* inode generation numbers seen; with the top bit */
    int32_t  depth_ok, depth_bad;   /* directory depths that are, are not, right */
    int32_t  born, hash_ok;     /* creation times with nanoseconds; hashes verified */
    uint8_t  maybe;             /* the systems that may have made it (FLM_*) */
    uint8_t  ruled_out;         /* the system named cannot have made it */
    uint8_t  backup_allow;      /* those the backup superblocks allow; 0: not read */
} ffs_state;

typedef struct filsys_desc {
    /* ---- format descriptor (static; set by filsys_getformat) ---- */
    const struct filsys_ops *ops;   /* backend vtable */
    const alloc_ops_t *alloc;       /* allocator (free-list or bitmap) */
    size_t      state_size;         /* sizeof the backend state struct */
    const char *name;               /* "-v" spelling */
    const byte_order_ops_t *bo;     /* byte-order ops (bo_le / bo_be / bo_me) */
    uint32_t    bsize;              /* logical block size (128 / 512 / 1024) */
    uint16_t    nicfree;            /* free-block cache depth (50 / 64 / 100) */
    uint16_t    nicinod;            /* free-inode cache depth */
    uint8_t     pack4;              /* 4-byte-aligned superblock fields (32V) */
    uint8_t     long_align;         /* V8 family: how its machine aligned a long */
    uint8_t     interleave;         /* Coherent s_m/s_n interleave */
    uint32_t    magic;              /* superblock magic word (0 = none) */
    uint32_t    magic2;             /* a second magic word of the same layout (0 = none) */
    int         magic_off;          /* byte offset of magic in the superblock */
    uint32_t    magic_alt[2];       /* other byte offsets of the magic in the volume (UFS2's
                                     * superblock may be in one of three places; 0 ends) */
    uint8_t     dyn_bsize;          /* block size comes from s_type (System V) */
    uint8_t     has_dinfo;          /* s_dinfo[4] sits before s_tfree (System III/V) */
    uint8_t     has_state;          /* s_state field present (SysV R4; R2/R3 leave s_fill[12]) */
    uint16_t    clean_off;          /* superblock byte of a clean flag, 0106 when the
                                     * volume was closed clean and 0 while it is
                                     * being written (Xenix s_clean, 644); 0 = none */
    uint8_t     repair;             /* fsck: open a volume not closed cleanly */
    uint8_t     system;             /* UFS: the system named, whose ways are
                                     * followed (filsys_flavor_t; 0: none) */
    uint8_t     ignore_magic;       /* -F: open despite a magic that matches neither order */
    uint8_t     fmod_back;          /* s_fmod sits N bytes before s_time (V7 2, 2.11BSD 3) */
    uint8_t     has_fmod;           /* s_fmod is a reliable clean flag (V6/V7 family; not V1/PDP-7/2.11BSD) */
    uint8_t     size_bits;          /* on-disk size-field width when it caps max_file (V6 24, V1 16; 0 = block map is the limit) */
    uint16_t    rootino;            /* root directory inode (1 / 2 / 41) */
    uint16_t    inode_size;         /* bytes per on-disk inode */
    uint8_t     ndaddr;             /* direct block addresses per inode */
    uint8_t     niaddr;             /* total block addresses per inode */
    uint8_t     addr_width;         /* bytes per on-disk di_addr entry (2/3/4) */
    uint8_t     daddr_wid;          /* bytes per block address in free list & indirect blocks (2/4) */
    uint8_t     df_nfree_wid;       /* bytes per df_nfree in a free-list *chain* block (2 V7 / 4 V8-family) */
    uint8_t     isize_count;        /* s_isize counts i-list blocks (V6) vs first data block (V7) */
    uint32_t    nindir;             /* block pointers per indirect block */
    uint32_t    ilarg_mask;         /* mode bit marking a "large" file (0 = none) */
    uint32_t    iallocated;         /* mode bit every live inode carries (0 = none).
                                     * V6's IALLOC: a created inode without it reads
                                     * back as free.  V1/PDP-7 set theirs inside their
                                     * own to_disk_mode. */
    uint8_t     large_single;       /* single-indirect slots in the large layout */
    uint8_t     large_double;       /* double-indirect slots in the large layout (0/1) */
    uint32_t    hiddenino;          /* an inode with no name by design (a journal file; 0 = none), set at open */
    uint8_t     badino;             /* bad-block inode (records bad i-list blocks; 0 = none).
                                     * A descriptor whose mkfs reserves a nameless inode must
                                     * set this, or fsck reports it as an unreferenced orphan. */
    filsys_bno_t (*ind_get)(const struct filsys_edition *, const uint8_t *buf, uint32_t i);
    void     (*ind_put)(const struct filsys_edition *, uint8_t *buf, uint32_t i, filsys_bno_t v);
    const struct word_codec *word;  /* PDP-7 word container codec (NULL = byte-addressed) */
    uint32_t    link_max;           /* most links an inode may have (EMLINK past it) */
    uint64_t    sbat;               /* fsck -b: read this copy of the superblock,
                                     * at this byte of the volume (UFS) */
    uint8_t     nocheck;            /* 1 = filsys cannot check this format yet */
    uint8_t     is_ufs;             /* Berkeley FFS: systems, sector counts, -b */
    uint32_t    sb_off;             /* UFS: the superblock's usual byte */
    uint8_t     detect_geom;        /* a mount takes geometry and packing from
                                     * detection even with the edition named */
    uint8_t     no_resolve_dups;    /* fsck cannot resolve duplicate blocks */
    uint32_t    uid_max;            /* largest owner or group (0 = 32767) */
    uint16_t    stat_unit;          /* unit of allocated_blocks (0 = the block size) */
    uint8_t     max_namlen;         /* longest entry name (8 / 14 / 63) */
    uint8_t     dirent_size;        /* bytes per fixed entry (0 = variable) */
    uint8_t     synth_dot;          /* the iterator synthesizes "." / ".." (PDP-7) */
    uint8_t     freemap;            /* V8-family free-space form (V8_FREEMAP_*); 0 = free list */
    /* on-disk type field (V6/V7/BSD211 family); 0 for V1/PDP-7 */
    uint16_t    ifmt, ifdir, ifreg, ifchr, ifblk, iflnk, ifsock, ifmpc, ifmpb;
    uint16_t    ififo;              /* named pipe: System III/V, Xenix, Coherent */
    /* mode conversion (NULL = derive from the constants above) */
    mode_t   (*to_posix_mode)(const struct filsys_edition *, const filsys_inode_t *);
    int      (*is_dir)(const struct filsys_edition *, const filsys_inode_t *);
    int      (*is_device)(const struct filsys_edition *, const filsys_inode_t *);
    uint32_t (*to_disk_mode)(const struct filsys_edition *, mode_t m, int type);
    uint32_t (*chmod_mode)(const struct filsys_edition *, uint32_t old_mode, mode_t m);
    /* Superblock codec: decode/encode the block-1 bytes into/from the in-core
     * fields (isize, fsize, free-list cache, totals, fmod, time).  NULL = the
     * V7-family inline codec; the V8-family sets these to its own rearranged
     * layout (v8_sb_decode/v8_sb_encode). */
    int  (*sb_decode)(struct filsys_edition *fs, const uint8_t *sb);
    int  (*sb_encode)(struct filsys_edition *fs, uint8_t *sb);
    uint8_t     no_boot;            /* no boot block: the superblock is block 0 */
    /* The free list's spacing, for the editions whose own mkfs and fsck lay
     * it in groups from the end of the disk down (v7_spaced): mkfs's m and
     * n, fsck's for a superblock whose own are unusable, the largest n fsck
     * takes, and mkfs's MAXFN, to which it cuts a larger one. */
    uint16_t    mkfs_m, mkfs_n, fsck_m, fsck_n, max_n, mkfs_max;
    uint8_t     dir_wide;           /* variable directory records with 32-bit
                                     * inode numbers, in blocks of bsize */
} filsys_desc_t;

/* A mount's scratch blocks: a stack frame is too small for a block, so each
 * function that needs one has a slot of its own here, filled when first used
 * and freed with the mount.  A slot belongs to one function, which must not be
 * able to re-enter itself; recursive walks allocate their own.  One thread at
 * a time uses a mount. */
enum filsys_slot {
    SC_BALLOC_BUF,
    SC_BALLOC_Z,
    SC_BFREE_BUF,
    SC_V8_BITMAP_LOAD_BLK,
    SC_V8_BITMAP_BALLOC_Z,
    SC_V8_BITMAP_SYNC_BLK,
    SC_BMAP_IND_FOLLOW_BUF,
    SC_BMAP_BUF,
    SC_SEEK_DATA_BUF,
    SC_DIR_LOOKUP_BLK,
    SC_DIR_ADD_BLK,
    SC_DIR_REMOVE_BLK,
    SC_TRUNCATE_INODE_ZEROS,
    SC_SUPER_WRITE_SB,
    SC_READ_INODE_RAW,
    SC_WRITE_INODE_RAW,
    SC_FILE_READ_BLK,
    SC_FILE_WRITE_BLK,
    SC_V6_READ_INODE_RAW,
    SC_V6_WRITE_INODE_RAW,
    SC_FFS_DINODE_SEC,
    SC_FFS_DINODE_PUT_SEC,
    SC_FFS_CLEAR_INODE_DI,
    SC_FFS_READ_INODE_DI,
    SC_FFS_EXT_RUNS_DI,
    SC_FFS_INLINE_WRITE_DI,
    SC_FFS_INLINE_READ_DI,
    SC_FFS_ALLOCATED_DI,
    SC_FFS_NOTE_PARENT_PDI,
    SC_FFS_NOTE_PARENT_DI,
    SC_FFS_PUT_ROOT_DI,
    SC_V1FS_READ_INODE_RAW,
    SC_V1FS_WRITE_INODE_RAW,
    SC_V1FS_BALLOC_Z,
    SC_READ_WORDS_RAW,
    SC_WRITE_WORDS_RAW,
    SC_PDP7FS_SUPER_WRITE_SB,
    SC_INODE_READ_WORD_WORDS,
    SC_INODE_WRITE_WORD_WORDS,
    SC_P7FS_READ_BLOCK_WORDS,
    SC_P7FS_WRITE_BLOCK_WORDS,
    SC_P7FS_BLK_GET_WORDS,
    SC_P7FS_BLK_PUT_WORDS,
    SC_P7FS_READ_INODE_WORDS,
    SC_P7FS_WRITE_INODE_WORDS,
    SC_P7FS_BALLOC_WORDS,
    SC_P7FS_BALLOC_Z,
    SC_P7FS_BFREE_WORDS,
    SC_P7FS_BFREE_NW,
    SC_P7FS_IALLOC_WORDS,
    SC_P7FS_IFREE_WORDS,
    SC_FFS_WRITE_INODE_DI,
    SC_BSD211_DIR_ADD_CHUNK,
    SC_SAY_TEXT,
    FILSYS_NSLOT
};

typedef struct filsys_edition {
    filsys_desc_t desc;   /* the static format descriptor (a mutable per-mount copy) */
    struct { uint8_t *p; uint32_t n; } scratch[FILSYS_NSLOT];

    /* ---- runtime (filled by v7fs_open) ---- */
    int        fd;             /* open disk image */
    int        readonly;
    uint8_t    quiet;        /* a survey: the check counts and prints nothing */
    filsys_report_t report;    /* where messages go; NULL = the host's own */
    void      *report_arg;
    const filsys_io_t *io;     /* raw byte-slice transport (default: filsys_io_file) */
    void      *io_state;       /* state of a stacked transport (a disk-label
                                * slice, label.c), or NULL.  When set, io
                                * offsets are slice-relative and imgsize is
                                * the slice's length. */
    const char *label;         /* the disk-label kind the user named (label.c:
                                * "none" for no label), or NULL: found */
    uint64_t   base;           /* byte offset of this filesystem within the file */
    uint64_t   imgsize;        /* backing file size (0 = unknown: mkfs/detect) */
    /* in-core superblock (kept in sync with block 1) */
    uint32_t   isize;
    filsys_bno_t   fsize;
    uint32_t   maxino;         /* inode slots (V1 reads it; V7/V6 derive it) */
    uint32_t   freelist;       /* PDP-7 on-disk free-list head (block 0 word 0) */
    const p7_data_codec_t *data_codec;  /* PDP-7 file data; NULL = text7 */
    union {                     /* allocator state: free-list cache or bitmap */
        freelist_state fl;
        bitmap_state   bm;
    };
    uint32_t   time;           /* last superblock update */
    uint16_t   m;              /* s_m interleave factor (coherent) */
    uint16_t   n;              /* s_n interleave factor (coherent) */
    uint32_t   unique;         /* s_unique (coherent) */
    ffs_state  ffs;
    int        fmod;           /* s_fmod: superblock modified flag (dirty) */
    int        fl_dirty;       /* the free list has unflushed allocations: the
                                  superblock must be flushed before an inode that
                                  references a newly-allocated block (else a crash
                                  leaves the block both free and referenced) */
    /* V8-family bitmap state (heap-backed; NULL for free-list forms).  bit i is
     * set iff the block is free; v8_base maps bit 0 to its block number
     * (s_isize for the in-superblock bitmap, 0 for the out-of-superblock one). */
    uint8_t  *v8_bits;
    filsys_bno_t  v8_nbits;
    filsys_bno_t  v8_base;
    filsys_bno_t  v8_nblks;        /* on-disk bitmap blocks (0 = in-superblock) */
    filsys_bno_t  v8_blk_start;    /* first on-disk bitmap block (out-of-superblock) */
} filsys_edition_t;

/* Drop a stacked transport (a disk-label slice) if one is bound.  Safe to call
 * on any edition, bound or not, any number of times. */
static inline void filsys_io_release(filsys_edition_t *fs) {
    if (fs && fs->io && fs->io->release)
        fs->io->release(fs);
}

/* State of a directory iterator (filsys_dir_seek/next/release).  `buf` is the
 * chunk buffer (filsys_bufsize); it is heap-owned and freed by release, so
 * it never sits on a caller's stack.  The per-format dir_iter reads a chunk on
 * demand and hands back a pointer into buf. */
typedef struct filsys_iter_state {
    filsys_edition_t *fs;
    filsys_inode_t    ip;        /* the directory inode */
    uint8_t          *buf;       /* chunk buffer, owned */
    size_t            buf_n;     /* bytes valid in buf */
    size_t            buf_off;   /* directory byte offset of buf[0] */
    uint64_t          next_off;  /* resume token: the next entry to emit */
    size_t            bufsz;     /* bytes allocated at buf (filsys_bufsize) */
} filsys_iter_state_t;

/* The bytes a block buffer for this volume holds: its block size, and never
 * less than V7_MAXBSIZE (PDP-7's word block is larger than its bsize, and a
 * superblock is read before the size is known). */
static inline size_t filsys_bufsize(const filsys_edition_t *fs) {
    return fs->desc.bsize > V7_MAXBSIZE ? fs->desc.bsize : (size_t)V7_MAXBSIZE;
}

/* A message about this volume, as printf forms it, to its report sink; nothing
 * while fs->quiet.  FILSYS_SAY_LEN holds the longest, ncheck's path. */
enum { FILSYS_SAY_LEN = 1280 };
void filsys_say(struct filsys_edition *fs, const char *fmt, ...)
    __attribute__((__format__(__printf__, 2, 3)));

/* Slot `slot`'s block, of at least `n` bytes, or NULL; and all of them freed. */
void *filsys_scratch(struct filsys_edition *fs, int slot, size_t n);
void filsys_scratch_free(struct filsys_edition *fs);

#endif /* FILSYS_COMMON_H */
