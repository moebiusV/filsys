/* filsys_format.c - the per-format descriptor table.
 *
 * Each edition's on-disk constants and structural predicates (mode conversion,
 * device/directory detection) live here as a filsys_desc_t row; filsys.c and
 * the standalone tools look a format up by edition and read its descriptor
 * rather than switching on the edition.  Adding a format is a new row.
 *
 * SPDX-License-Identifier: ISC
 */
#ifndef _KERNEL   /* libc's visibility; in a kernel it would hide the BSD types */
#define _XOPEN_SOURCE 700   /* POSIX 2008 and the S_IF* names, which the BSDs keep for X/Open */
#endif

#include "filsys_sys.h"
#include "filsys.h"
#include "v7fs.h"
#include "filsys_ops.h"
#include "ffs.h"
#include "v1fs.h"
#include "pdp7fs.h"

/* POSIX mode -> V1's on-disk flag word.  V1 has a two-class permission model
 * (owner r/w/x, non-owner r/w) with no group or sticky bit, a single universal
 * exec bit, and regular files carry no type bit (only IALLOC).  Group/other
 * read-write collapse onto the non-owner bits; owner-exec drives the universal
 * exec bit. */
static uint16_t to_v1_mode(mode_t m, int isdir) {
    uint16_t f = V1_IALLOC;
    if (isdir) f |= V1_IFDIR;
    if (m & S_IRUSR) f |= V1_IREAD;
    if (m & S_IWUSR) f |= V1_IWRITE;
    if (m & S_IXUSR) f |= V1_IEXEC;
    if ((m & S_IRGRP) || (m & S_IROTH)) f |= V1_OREAD;
    if ((m & S_IWGRP) || (m & S_IWOTH)) f |= V1_OWRITE;
    if (m & S_ISUID) f |= V1_ISUID;
    return f;
}

/* POSIX mode -> PDP-7's on-disk flag word: I_USED + four permission bits
 * (owner r/w, world r/w; no execute, no group). */
static uint32_t to_p7_mode(mode_t m, int isdir) {
    uint32_t f = P7_IUSED;
    if (isdir) f |= P7_IDIR;
    if (m & S_IRUSR) f |= P7_IOREAD;
    if (m & S_IWUSR) f |= P7_IOWRITE;
    if ((m & S_IRGRP) || (m & S_IROTH)) f |= P7_IWREAD;
    if ((m & S_IWGRP) || (m & S_IWOTH)) f |= P7_IWWRITE;
    return f;
}

/* V1's mode conversion: a two-class permission model, a single universal exec
 * bit, devices identified by inode number (< 41), and regular files carrying
 * no type bit. */
static mode_t v1_to_posix_mode(const filsys_edition_t *f, const filsys_inode_t *ip) {
    (void)f;
    mode_t m = (ip->mode & V1_IFDIR) ? S_IFDIR : S_IFREG;
    if (ip->mode & V1_IREAD)  m |= S_IRUSR;
    if (ip->mode & V1_IWRITE) m |= S_IWUSR;
    if (ip->mode & V1_IEXEC)  m |= S_IXUSR | S_IXGRP | S_IXOTH;
    if (ip->mode & V1_OREAD)  m |= S_IRGRP | S_IROTH;
    if (ip->mode & V1_OWRITE) m |= S_IWGRP | S_IWOTH;
    if (ip->mode & V1_ISUID)  m |= S_ISUID;
    return m;
}
static int v1_is_dir(const filsys_edition_t *f, const filsys_inode_t *ip) {
    (void)f;
    return (ip->mode & V1_IFDIR) != 0;
}
static int v1_is_device(const filsys_edition_t *f, const filsys_inode_t *ip) {
    (void)f;
    return ip->ino < V1_ROOTINO;   /* V1: devices by inode number */
}
static uint32_t v1_to_disk_mode(const filsys_edition_t *f, mode_t m, int type) {
    (void)f;
    return to_v1_mode(m, type == FILSYS_FT_DIR);
}
static uint32_t v1_chmod_mode(const filsys_edition_t *f, uint32_t old, mode_t m) {
    (void)f;
    /* V1 chmod replaces the low six permission bits (preserving IALLOC/IFDIR/
     * ILARG) and, like V1's sys/chmod, clears setuid+exec on directories. */
    uint16_t bits = to_v1_mode(m, 0) & (uint16_t)0077;
    if (old & V1_IFDIR)
        bits &= (uint16_t)~(V1_ISUID | V1_IEXEC);
    return (old & (uint16_t)~0077) | bits;
}

/* PDP-7's mode conversion: four permission bits (owner r/w, world r/w), no
 * execute, devices as I_SPECIAL inodes, directories as I_DIRECTORY. */
static mode_t p7_to_posix_mode(const filsys_edition_t *f, const filsys_inode_t *ip) {
    (void)f;
    mode_t m = (ip->mode & P7_IDIR)  ? S_IFDIR :
               (ip->mode & P7_ISPEC) ? S_IFCHR : S_IFREG;
    if (ip->mode & P7_IOREAD)  m |= S_IRUSR;
    if (ip->mode & P7_IOWRITE) m |= S_IWUSR;
    if (ip->mode & P7_IWREAD)  m |= S_IRGRP | S_IROTH;
    if (ip->mode & P7_IWWRITE) m |= S_IWGRP | S_IWOTH;
    return m;
}
static int p7_is_dir(const filsys_edition_t *f, const filsys_inode_t *ip) {
    (void)f;
    return (ip->mode & P7_IDIR) != 0;
}
static int p7_is_device(const filsys_edition_t *f, const filsys_inode_t *ip) {
    (void)f;
    return (ip->mode & P7_ISPEC) != 0;
}
static uint32_t p7_to_disk_mode(const filsys_edition_t *f, mode_t m, int type) {
    (void)f;
    uint32_t mode = to_p7_mode(m, type == FILSYS_FT_DIR);
    if (type == FILSYS_FT_CHR || type == FILSYS_FT_BLK)
        mode |= P7_ISPEC;
    return mode;
}
static uint32_t p7_chmod_mode(const filsys_edition_t *f, uint32_t old, mode_t m) {
    (void)f;
    uint32_t bits = to_p7_mode(m, 0) & (uint32_t)017;
    return (old & ~(uint32_t)017) | bits;
}

/* V9/V10 mode: bit 01000 is ICONC (concurrency), not ISVTX (sticky).  When
 * clear, 04000/02000 are setuid/setgid as usual; when set, ICCTYP (07000) is
 * the concurrency type and the setuid/setgid bits are NOT reported (docs/
 * impl-v10fs.md §5.7).  V8 keeps V7's ISVTX and uses the shared derivation. */
static mode_t v910_to_posix_mode(const filsys_edition_t *f, const filsys_inode_t *ip) {
    mode_t m = ip->mode & 0777;                    /* permissions */
    if (!(ip->mode & V8_ICONC)) {
        if (ip->mode & 04000) m |= S_ISUID;
        if (ip->mode & 02000) m |= S_ISGID;
    }
    uint32_t t = ip->mode & f->desc.ifmt;
    if (t == f->desc.ifdir)
        m |= S_IFDIR;
    else if (t == f->desc.ifchr || (f->desc.ifmpc && t == f->desc.ifmpc))
        m |= S_IFCHR;
    else if (t == f->desc.ifblk || (f->desc.ifmpb && t == f->desc.ifmpb))
        m |= S_IFBLK;
    else if (f->desc.iflnk && t == f->desc.iflnk)
        m |= S_IFLNK;
    else
        m |= S_IFREG;
    return m;
}

/* ---- format table -------------------------------------------------------- */

/* The V7 format is the prototype for the V7-family variants (32V, Coherent,
 * Xenix, 2.9BSD): each copies it and overrides only what differs, so a new
 * variant is a few field assignments rather than a full descriptor row. */
static const filsys_desc_t v7 = {
    .ops = &v7fs_ops, .alloc = &freelist_alloc_ops,
    .state_size = sizeof(filsys_edition_t), .name = "v7",
    .bsize = V7_BSIZE, .bo = &bo_me,
    .nicfree = V7_NICFREE, .nicinod = V7_NICINOD,
    .inode_size = V7_INODESZ, .ndaddr = V7_NDADDR, .niaddr = V7_NIADDR,
    .addr_width = 3, .daddr_wid = 4, .df_nfree_wid = 2, .nindir = V7_NINDIR, .fmod_back = 2, .has_fmod = 1,
    .rootino = V7_ROOTINO, .badino = V7_BADFIN,
    .link_max = 32767, .max_namlen = V7_DIRSIZ, .dirent_size = V7_DIRENTSZ,
    .ifmt = V7_IFMT, .ifdir = V7_IFDIR, .ifreg = V7_IFREG,
    .ifchr = V7_IFCHR, .ifblk = V7_IFBLK, .ifmpc = V7_IFMPC, .ifmpb = V7_IFMPB,
};
static const filsys_desc_t v6 = {
    .ops = &v6fs_ops, .alloc = &freelist_alloc_ops,
    .state_size = sizeof(filsys_edition_t), .name = "v6",
    .bsize = V6_BSIZE, .bo = &bo_me,
    .nicfree = V6_NICFREE, .nicinod = V6_NICINOD,
    .inode_size = V6_INODESZ, .ndaddr = V6_NDADDR, .niaddr = V6_NIADDR,
    .daddr_wid = 2, .df_nfree_wid = 2, .nindir = V6_NINDIR, .isize_count = 1, .has_fmod = 1, .size_bits = 24, .rootino = V6_ROOTINO,
    .ilarg_mask = V6_ILARG, .iallocated = V6_IALLOC, .large_single = 7, .large_double = 1,
    .link_max = 127, .max_namlen = V6_DIRSIZ, .dirent_size = 2 + V6_DIRSIZ,
    .ifmt = V6_IFMT, .ifdir = V6_IFDIR, .ifchr = V6_IFCHR, .ifblk = V6_IFBLK,
};
static const filsys_desc_t v1 = {
    .ops = &v1fs_ops, .alloc = &bitmap_alloc_ops,
    .state_size = sizeof(filsys_edition_t), .name = "v1",
    .bsize = V1_BSIZE, .bo = &bo_me,
    .inode_size = V1_INODESZ, .ndaddr = V1_NDADDR, .niaddr = V1_NIADDR,
    .daddr_wid = 2, .nindir = V1_NINDIR, .has_fmod = 0, .size_bits = 16,
    .ilarg_mask = V1_ILARG, .large_single = 8, .large_double = 0,
    .rootino = V1_ROOTINO, .link_max = 127, .max_namlen = V1_DIRSIZ, .dirent_size = V1_DIRENTSZ,
    .to_posix_mode = v1_to_posix_mode, .is_dir = v1_is_dir,
    .is_device = v1_is_device, .to_disk_mode = v1_to_disk_mode,
    .chmod_mode = v1_chmod_mode,
};
static const filsys_desc_t pdp7 = {
    .ops = &p7fs_ops, .alloc = &pdp7_alloc_ops,
    .state_size = sizeof(filsys_edition_t), .name = "pdp7",
    .detect_geom = 1,
    .bsize = P7_WSIZE * 2, .bo = &bo_me,
    .inode_size = P7_INODESZ, .ndaddr = P7_NIADDR, .niaddr = P7_NIADDR,
    .nindir = P7_NINDIR, .ilarg_mask = P7_ILARG, .large_single = 7, .large_double = 0, .has_fmod = 0,
    .ind_get = p7_ind_get, .ind_put = p7_ind_put, .word = &word_rb09,
    .link_max = 131071, .max_namlen = P7_DIRSIZ, .dirent_size = P7_DIRENTSZ,
    .rootino = P7_ROOTINO, .synth_dot = 1,
    .to_posix_mode = p7_to_posix_mode, .is_dir = p7_is_dir,
    .is_device = p7_is_device, .to_disk_mode = p7_to_disk_mode,
    .chmod_mode = p7_chmod_mode,
};
static const filsys_desc_t bsd211 = {
    .ops = &bsd211fs_ops, .alloc = &freelist_alloc_ops,
    .state_size = sizeof(filsys_edition_t), .name = "bsd211",
    .no_resolve_dups = 1,
    .bsize = BSD211_BSIZE, .bo = &bo_me,
    /* 2.11BSD mkfs.c, and fsck's STEPSIZE, CYLSIZE and MAXCYL */
    .mkfs_m = 2, .mkfs_n = 100, .fsck_m = 7, .fsck_n = 400, .max_n = 500, .mkfs_max = 750,
    .nicfree = BSD211_NICFREE, .nicinod = BSD211_NICINOD,
    .inode_size = BSD211_INODESZ, .ndaddr = BSD211_NDADDR, .niaddr = BSD211_NIADDR,
    .addr_width = 4, .daddr_wid = 4, .df_nfree_wid = 2, .nindir = BSD211_NINDIR, .fmod_back = 3, .has_fmod = 0,
    .rootino = BSD211_ROOTINO, .badino = V7_BADFIN,
    .link_max = 32767, .max_namlen = BSD211_MAXNAMLEN, .dirent_size = 0,
    .ifmt = BSD211_IFMT, .ifdir = BSD211_IFDIR, .ifreg = BSD211_IFREG,
    .ifchr = BSD211_IFCHR, .ifblk = BSD211_IFBLK,
    .iflnk = BSD211_IFLNK, .ifsock = BSD211_IFSOCK,
};

/* RetroBSD (sys/include/fs.h, inode.h, dir.h): 2.11BSD made 32-bit and
 * little-endian, its superblock in block 0 with a magic word at each end. */
static const filsys_desc_t retrobsd = {
    .ops = &bsd211fs_ops, .alloc = &freelist_alloc_ops,
    .state_size = sizeof(filsys_edition_t), .name = "retrobsd",
    .no_resolve_dups = 1, .no_boot = 1, .dir_wide = 1,
    /* fsutil and fsck.c: no spacing, from the last block down */
    .mkfs_m = 1, .mkfs_n = 1, .fsck_m = 1, .fsck_n = 1, .max_n = 1, .mkfs_max = 1,
    .uid_max = UINT32_MAX - 1,      /* u_int; all ones is chown's "no change" */
    .bsize = BSD211_BSIZE, .bo = &bo_le,
    .nicfree = RETRO_NICFREE, .nicinod = RETRO_NICINOD,
    .inode_size = BSD211_INODESZ, .ndaddr = BSD211_NDADDR, .niaddr = BSD211_NIADDR,
    .addr_width = 4, .daddr_wid = 4, .df_nfree_wid = 4, .nindir = BSD211_NINDIR, .has_fmod = 0,
    .sb_decode = retrobsd_sb_decode, .sb_encode = retrobsd_sb_encode,
    .magic = RETRO_MAGIC1, .magic_off = 0,
    .rootino = BSD211_ROOTINO, .badino = V7_BADFIN,
    .link_max = 32767, .max_namlen = BSD211_MAXNAMLEN, .dirent_size = 0,
    .ifmt = BSD211_IFMT, .ifdir = BSD211_IFDIR, .ifreg = BSD211_IFREG,
    .ifchr = BSD211_IFCHR, .ifblk = BSD211_IFBLK,
    .iflnk = BSD211_IFLNK, .ifsock = BSD211_IFSOCK,
};

/* The V8-family (Eighth/Ninth/Tenth Edition) is the V7 inode/dir/bmap engine
 * with a rearranged superblock (v8_sb_decode/v8_sb_encode), a larger block size
 * (1K/8K), and IFLNK symlinks.  The V8 prototype is the 1K free-list form; v9
 * and v10 override byte order / block size / free-cache depth from it. */
static const filsys_desc_t v8 = {
    .ops = &v7fs_ops, .alloc = &freelist_alloc_ops,
    .state_size = sizeof(filsys_edition_t), .name = "v8",
    .detect_geom = 1,
    .bsize = 1024, .bo = &bo_le,
    /* V8, V9 and V10 mkfs.c, and their fsck.c */
    .mkfs_m = 3, .mkfs_n = 1000, .fsck_m = 9, .fsck_n = 400, .max_n = 1000, .mkfs_max = 1000,
    .nicfree = V8_NICFREE_SMALL, .nicinod = V7_NICINOD,
    .inode_size = V7_INODESZ, .ndaddr = V7_NDADDR, .niaddr = V7_NIADDR,
    .addr_width = 3, .daddr_wid = 4, .df_nfree_wid = 4, .has_fmod = 1, .nindir = 1024 / 4,
    /* their mkfs.c writes inode 1 as V7's does: the bad-block file */
    .rootino = V7_ROOTINO, .badino = V7_BADFIN,
    .link_max = 32767, .max_namlen = V7_DIRSIZ, .dirent_size = V7_DIRENTSZ,
    .freemap = V8_FREEMAP_LIST,
    .sb_decode = v8_sb_decode, .sb_encode = v8_sb_encode,
    .long_align = 4,     /* the VAX */
    .ifmt = V7_IFMT, .ifdir = V7_IFDIR, .ifreg = V7_IFREG,
    .ifchr = V7_IFCHR, .ifblk = V7_IFBLK, .iflnk = V8_IFLNK,
};

/* The block size is the volume's own, set by ffs_open; 512 here is only what
 * a probe's start offsets must be a multiple of.  The magic word is 8192+1372
 * bytes in, and magic_byte_offset adds bsize. */
static const filsys_desc_t ufs1 = {
    .ops = &ffs_ops, .alloc = &ffs_alloc_ops,
    .state_size = sizeof(filsys_edition_t), .name = "ufs1",
    .is_ufs = 1, .sb_off = 8192,
    .bsize = 512, .bo = &bo_le,
    .magic = FFS_UFS1_MAGIC, .magic_off = FFS_MAGIC_OFF - 512,
    .inode_size = 128, .ndaddr = 12, .niaddr = 15, .addr_width = 4,
    .daddr_wid = 4, .nindir = 512 / 4,
    .rootino = FFS_ROOTINO, .link_max = 32767, .max_namlen = FFS_MAXNAMLEN,
    .has_fmod = 1, .uid_max = 0xfffffffeu, .stat_unit = 512,
    .ifmt = V7_IFMT, .ifdir = V7_IFDIR, .ifreg = V7_IFREG,
    .ifchr = V7_IFCHR, .ifblk = V7_IFBLK, .iflnk = V8_IFLNK,
    .ifsock = BSD211_IFSOCK, .ififo = V7_IFIFO,
};

/* UFS2: the same layout with 64-bit addresses, sizes and times in a 256-byte
 * inode.  Its superblock is usually at 65536; ffsfs.c looks at the other places
 * BSD does.  The magic is in the standard place, 1372 bytes in. */
static const filsys_desc_t ufs2 = {
    .ops = &ffs_ops, .alloc = &ffs_alloc_ops,
    .state_size = sizeof(filsys_edition_t), .name = "ufs2",
    .is_ufs = 1, .sb_off = 65536,
    .bsize = 512, .bo = &bo_le,
    .magic = FFS_UFS2_MAGIC, .magic2 = FFS_UFS2EA_MAGIC, .magic_off = 65536 + 1372 - 512,
    .magic_alt = { 8192 + 1372, 262144 + 1372 },
    .inode_size = 256, .ndaddr = 12, .niaddr = 15, .addr_width = 8,
    .daddr_wid = 8, .nindir = 512 / 8,
    .rootino = FFS_ROOTINO, .link_max = 32767, .max_namlen = FFS_MAXNAMLEN,
    .has_fmod = 1, .uid_max = 0xfffffffeu, .stat_unit = 512,
    .ifmt = V7_IFMT, .ifdir = V7_IFDIR, .ifreg = V7_IFREG,
    .ifchr = V7_IFCHR, .ifblk = V7_IFBLK, .iflnk = V8_IFLNK,
    .ifsock = BSD211_IFSOCK, .ififo = V7_IFIFO,
};

filsys_desc_t filsys_getformat(int edition) {
    switch (edition) {
    case FILSYS_PDP7:   return pdp7;
    case FILSYS_V1:     return v1;
    case FILSYS_V6:     return v6;
    case FILSYS_BSD211: return bsd211;
    case FILSYS_RETROBSD: return retrobsd;
    case FILSYS_V7:     return v7;
    case FILSYS_UFS1:   return ufs1;
    case FILSYS_UFS2:   return ufs2;
    case FILSYS_V8:     return v8;
    case FILSYS_V9: {
        /* Ninth Edition: the Sun-3 port, 8K blocks, big-endian.  NICFREE 946
         * (the V8-family free-list cache depth for an 8K superblock). */
        filsys_desc_t f; memcpy(&f, &v8, sizeof f);
        f.name = "v9"; f.bsize = 8192; f.bo = &bo_be;
        f.nicfree = V8_NICFREE_LARGE; f.nindir = 8192 / 4;
        f.long_align = 2;   /* the 68000 */
        f.to_posix_mode = v910_to_posix_mode;   /* ICONC/ICCTYP, not ISVTX */
        return f;
    }
    case FILSYS_V10: {
        /* Tenth Edition: the 1K free-list default is byte-identical to V8's;
         * the 4K in-/out-of-superblock bitmap forms are selected by -o
         * overrides (Task 6). */
        filsys_desc_t f; memcpy(&f, &v8, sizeof f);
        f.name = "v10";
        f.to_posix_mode = v910_to_posix_mode;   /* ICONC/ICCTYP, not ISVTX */
        return f;
    }
    case FILSYS_32V: {
        filsys_desc_t f; memcpy(&f, &v7, sizeof f);
        f.name = "vax32"; f.bo = &bo_le; f.pack4 = 1;
        return f;
    }
    case FILSYS_BSD41: {
        /* The VAX releases from 3BSD to 4.1BSD: 32V with clustered 1K blocks
         * (their sys/h/param.h, CLSIZE 2) and an int df_nfree in fblk. */
        filsys_desc_t f; memcpy(&f, &v7, sizeof f);
        f.name = "bsd41"; f.bo = &bo_le; f.pack4 = 1;
        f.bsize = 1024; f.nindir = 1024 / 4;
        f.nicfree = V7_BSD41_NICFREE; f.df_nfree_wid = 4;
        return f;
    }
    case FILSYS_COHERENT: {
        filsys_desc_t f; memcpy(&f, &v7, sizeof f);
        f.name = "coherent"; f.ififo = V7_IFIFO; f.nicfree = V7_COH_NICFREE; f.interleave = 1;
        return f;
    }
    case FILSYS_XENIX: {
        filsys_desc_t f; memcpy(&f, &v7, sizeof f);
        f.name = "xenix"; f.ififo = V7_IFIFO; f.bsize = 1024; f.bo = &bo_le; f.nicfree = V7_XEN_NICFREE;
        f.clean_off = 644;   /* s_clean (add-on/xx/sys/fs/xxfilsys.h) */
        f.nindir = 1024 / 4; f.magic = V7_XEN_MAGIC; f.magic_off = 0x3F8;
        return f;
    }
    case FILSYS_BSD29: {
        filsys_desc_t f; memcpy(&f, &v7, sizeof f);
        f.name = "bsd29"; f.bsize = 1024; f.ndaddr = 4; f.niaddr = 7; f.nindir = 1024 / 4;
        /* 2.9BSD mkfs.c, and its fsck.c */
        f.mkfs_m = 5; f.mkfs_n = 10; f.fsck_m = 9; f.fsck_n = 400; f.max_n = 500; f.mkfs_max = 500;
        return f;
    }
    case FILSYS_SYSIII: {
        /* System III's s5fs is the 32V (VAX) layout, not the PDP-11 V7 packing:
         * daddr_t/time_t are 4-byte aligned (s_fsize @4, s_free @12, s_ninode
         * @212, s_time @420) and little-endian, with no magic and no s_state.
         * The sysIII_vax_root.img distribution image reads as 32V (findfs
         * reports it), so sysiii is the 32V/V7 shape with a distinct name.
         * The PDP-11 form is the same struct packed (V7 packing): -o arch=pdp11
         * clears pack4 and switches to middle-endian. */
        filsys_desc_t f; memcpy(&f, &v7, sizeof f);
        f.name = "sysiii"; f.ififo = V7_IFIFO; f.bo = &bo_le; f.pack4 = 1; f.has_dinfo = 1;
        /* System III mkfs.c, and its fsck.c */
        f.mkfs_m = 3; f.mkfs_n = 500; f.fsck_m = 9; f.fsck_n = 400; f.max_n = 500; f.mkfs_max = 500;
        return f;
    }
    case FILSYS_SVR2: {
        /* System V Release 2/3: the 4-byte-aligned s5fs layout (daddr_t/time_t
         * are 4-byte aligned, so s_ninode is at 212 and s_inode at 214), plus
         * s_dinfo[4] between s_time and s_tfree, and s_magic/s_type at the tail.
         * The byte order is the arch's, not the edition's: default little-endian
         * (VAX/x86), overridden by -o arch=3b2 / -o arch=68k for the big-endian
         * ports. */
        filsys_desc_t f; memcpy(&f, &v7, sizeof f);
        f.name = "sysvr2"; f.ififo = V7_IFIFO; f.bo = &bo_le; f.pack4 = 1;
        f.magic = V7_SYSV_MAGIC; f.magic_off = V7_SYSV_MAGIC_OFF; f.dyn_bsize = 1;
        f.has_dinfo = 1;
        /* struct fblk's df_nfree is an `int`: 4 bytes on every port with the
         * magic.  A 2-byte read finds the high half (0) on a big-endian disk. */
        f.df_nfree_wid = 4;
        return f;
    }
    case FILSYS_SVR4: {
        /* System V Release 4: the same on-disk layout as sysvr2, plus an
         * s_state field at offset 500 (R2/R3 leave that as s_fill[12]).  The
         * clean/dirty values are FsOKAY/FsACTIVE, written by super_write. */
        filsys_desc_t f; memcpy(&f, &v7, sizeof f);
        f.name = "sysvr4"; f.ififo = V7_IFIFO; f.bo = &bo_le;
        f.pack4 = 1;
        f.magic = V7_SYSV_MAGIC; f.magic_off = V7_SYSV_MAGIC_OFF; f.dyn_bsize = 1;
        f.has_state = 1;
        f.has_dinfo = 1;
        f.df_nfree_wid = 4;   /* int df_nfree, as sysvr2 */
        return f;
    }
    default: {
        filsys_desc_t f = {0};
        return f;   /* ops == NULL marks an unknown edition */
    }
    }
}

/* The three check-side ops shared across every edition, expressed once against
 * the descriptor fields.  The per-edition *_check_op / *_is_clean /
 * *_max_file_op wrappers were identical or a function of the descriptor, so the
 * ops tables point here instead.  Lives here (not filsys.c) so the standalone
 * mkfs/fsck, which compile the format/backend files but not the facade, link
 * them too. */

int filsys_check_op(filsys_edition_t *fs) {
    filsys_check_t rep;
    return filsys_check_common(&fs->desc, fs, &rep, 0);
}

int filsys_is_clean(filsys_edition_t *fs) {
    return fs->desc.has_fmod ? fs->fmod == 0 : 0;
}

uint64_t filsys_max_file_op(const filsys_desc_t *fs) {
    /* The block-mapping capacity (direct + single + double + triple indirect),
     * capped first at INT32_MAX -- these editions' kernels keep off_t in a
     * signed long and read a larger size as negative, whatever the block map
     * reaches -- and then by a narrower on-disk size field where one exists
     * (V6 24-bit, V1 16-bit).  UFS and word-addressed PDP-7 have their own. */
    uint64_t n = fs->nindir;
    uint64_t cap = (fs->ndaddr + n + n * n + n * n * n) * (uint64_t)fs->bsize;
    if (cap > INT32_MAX)
        cap = INT32_MAX;
    if (fs->size_bits) {
        uint64_t field = (1ULL << fs->size_bits) - 1;
        if (cap > field)
            cap = field;
    }
    return cap;
}

/* ---- V8-family geometry overrides ----------------------------------------- */

int filsys_apply_geom(filsys_desc_t *fmt, int ed, const filsys_geom_t *g,
                      const char **errmsg) {
    char *msgbuf = filsys_text(FILSYS_TEXT_GEOM);
    if (errmsg)
        *errmsg = NULL;

    uint32_t bs = g->blocksize ? g->blocksize : fmt->bsize;
    int fm = g->freemap;
    if (fm < 0)
        fm = (bs == 4096) ? V8_FREEMAP_BITMAP : V8_FREEMAP_LIST;   /* 4096 ⇒ bitmap */

    if (fm == V8_FREEMAP_BIGMAP && ed != FILSYS_V10) {
        snprintf(msgbuf, FILSYS_TEXT_LEN, "out-of-superblock bitmap is V10-only");
        if (errmsg) *errmsg = msgbuf;
        return -EINVAL;
    }

    /* V9 on a VAX kept V8's blocks and free cache (its sys/h.old); the 8K
     * blocks are the Sun-3 port's. */
    int vax_v9 = ed == FILSYS_V9 && bs != 8192;
    if (vax_v9 && g->byteorder && strcmp(g->byteorder, "le") != 0) {
        snprintf(msgbuf, FILSYS_TEXT_LEN,
                 "%u-byte V9 volumes are the VAX's, little-endian", bs);
        if (errmsg) *errmsg = msgbuf;
        return -EINVAL;
    }
    if (ed != FILSYS_V9 || vax_v9) {
        /* V8/V10 (and V9 on a VAX): one device-minor bit selects block size AND free-space form. */
        if (bs == 1024 && fm != V8_FREEMAP_LIST) {
            snprintf(msgbuf, FILSYS_TEXT_LEN, "1024-byte blocks imply a free list (BITFS clear)");
            if (errmsg) *errmsg = msgbuf;
            return -EINVAL;
        }
        if (bs == 4096 && fm == V8_FREEMAP_LIST) {
            snprintf(msgbuf, FILSYS_TEXT_LEN, "4096-byte blocks imply a bitmap (BITFS set)");
            if (errmsg) *errmsg = msgbuf;
            return -EINVAL;
        }
        if (bs != 1024 && bs != 4096) {
            snprintf(msgbuf, FILSYS_TEXT_LEN, "unsupported block size %u (1024 or 4096)", bs);
            if (errmsg) *errmsg = msgbuf;
            return -EINVAL;
        }
    }

    if (g->byteorder) {
        if (!strcmp(g->byteorder, "le")) fmt->bo = &bo_le;
        else if (!strcmp(g->byteorder, "be")) fmt->bo = &bo_be;
        else {
            snprintf(msgbuf, FILSYS_TEXT_LEN, "unknown byte order '%s' (le|be)", g->byteorder);
            if (errmsg) *errmsg = msgbuf;
            return -EINVAL;
        }
        /* V9 in the VAX's byte order has the VAX's alignment too */
        if (ed == FILSYS_V9)
            fmt->long_align = fmt->bo == &bo_be ? 2 : 4;
    }

    if (vax_v9) {
        fmt->bo = &bo_le;
        fmt->long_align = 4;
        fmt->nicfree = V8_NICFREE_SMALL;
    }

    fmt->bsize = bs;
    fmt->nindir = bs / 4;
    fmt->freemap = (uint8_t)fm;
    fmt->alloc = (fm == V8_FREEMAP_LIST) ? &freelist_alloc_ops : &v8_bitmap_alloc_ops;
    return 0;
}

/* ---- byte-order resolution ------------------------------------------------ */

static const char *bo_endian_name(const byte_order_ops_t *bo) {
    if (bo == &bo_le) return "little-endian";
    if (bo == &bo_be) return "big-endian";
    if (bo == &bo_me) return "middle-endian (PDP-11)";
    return "unknown";
}

/* Byte offset of a magic-bearing edition's 4-byte magic word within the image,
 * measured from the start of the filesystem.  System V keeps its 512-byte
 * superblock at byte 512 whatever the logical block size; Xenix keeps its magic
 * at byte 1016 of its block-1 superblock (1024 bytes). */
static off_t magic_byte_offset(const filsys_desc_t *fmt) {
    if (fmt->dyn_bsize)
        return 512 + (off_t)fmt->magic_off;
    return (off_t)(fmt->no_boot ? 0 : fmt->bsize) + fmt->magic_off;
}

int filsys_arch_layout(filsys_desc_t *fmt, const char *arch, const char **why) {
    const byte_order_ops_t *bo = filsys_arch_bo(arch);
    if (!bo) {
        if (why) *why = "unknown architecture";
        return -EINVAL;
    }
    fmt->bo = bo;
    if (filsys_arch_align(arch) == 2) {
        if (fmt->has_state) {
            /* No 2-byte-aligned port ran R4: there is no layout to write. */
            if (why) *why = "System V Release 4 did not run on that architecture";
            return -EINVAL;
        }
        fmt->pack4 = 0;
        if (fmt->magic == V7_SYSV_MAGIC)
            fmt->magic_off = V7_SYSV_MAGIC_OFF2;
    }
    return 0;
}

/* Is `w` one of the edition's magic words? */
static int magic_is(const filsys_desc_t *fmt, uint32_t w) {
    return w == fmt->magic || (fmt->magic2 && w == fmt->magic2);
}

/* Read the 4-byte magic word at byte `off` of the filesystem: through `via`'s
 * transport when one is bound (a slice of a labelled disk, whose bytes are not
 * at a flat file offset), else from the file. */
static int read_magic(const char *path, filsys_edition_t *via, off_t off,
                      uint8_t m[4], const char **errmsg) {
    char *msgbuf = filsys_text(FILSYS_TEXT_SNIFF);
    if (via && via->io) {
        if (via->io->read(via, m, 4, off) == 0)
            return 0;
    } else {
        const char *why = NULL;
        int rc = filsys_host_read_at(path, m, 4, (uint64_t)off, &why);
        if (rc == 0)
            return 0;
        if (why) {
            snprintf(msgbuf, FILSYS_TEXT_LEN, "cannot open image: %s", why);
            if (errmsg) *errmsg = msgbuf;
            return rc;
        }
    }
    snprintf(msgbuf, FILSYS_TEXT_LEN, "cannot read superblock magic at byte %lld",
             (long long)off);
    if (errmsg) *errmsg = msgbuf;
    return -EIO;
}

/* Resolve the byte order of a magic-bearing edition from its on-disk magic
 * word, and apply the user's `arch` (if any) against it.  The magic determines
 * the byte order, and the byte order determines whether the other superblock
 * fields parse -- the kernel reads s_magic in each byte order first, sets
 * s_bytesex, then reads everything else.  This is the same chicken-and-egg
 * resolved up front, so a big-endian volume opens whether or not the user
 * names the arch.
 *
 * On success fmt->bo is the resolved order and 0 is returned.  On failure a
 * negative errno is returned and *errmsg (if non-NULL) receives a static
 * description the caller should print.
 *
 *   arch == NULL   -- detect the order from the magic word (little-, big- or
 *                     middle-endian).  If it reads in none (a wrong magic) the
 *                     open is refused.
 *   arch != NULL   -- the user insists on `arch`.  A magic word that reads in
 *                     a different order is a conflict (EINVAL); a magic word
 *                     that reads in none is refused (EILSEQ) unless `force`.
 */
int filsys_resolve_byteorder(filsys_desc_t *fmt, const char *path,
                             uint64_t offset, const char *arch, int force,
                             const char **errmsg, filsys_edition_t *via) {
    char *msgbuf = filsys_text(FILSYS_TEXT_ARCH);
    if (errmsg)
        *errmsg = NULL;

    const byte_order_ops_t *arch_bo = NULL;
    if (arch) {
        arch_bo = filsys_arch_bo(arch);
        if (!arch_bo) {
            snprintf(msgbuf, FILSYS_TEXT_LEN, "unknown architecture '%s'", arch);
            if (errmsg) *errmsg = msgbuf;
            return -EINVAL;
        }
        /* The PDP-11 and the 68k pack the s5fs superblock (2-byte alignment
         * for 32-bit fields), unlike the VAX/x86/3B2 ports.  The magic, read
         * below, still decides where it is: the image is the evidence. */
        if (filsys_arch_align(arch) == 2)
            fmt->pack4 = 0;
        if (filsys_arch_align(arch) == 2 && fmt->magic == V7_SYSV_MAGIC &&
            !fmt->has_state)
            fmt->magic_off = V7_SYSV_MAGIC_OFF2;
    }

    /* No magic word: nothing to detect; the arch (if any) simply wins. */
    if (!fmt->magic) {
        if (arch_bo)
            fmt->bo = arch_bo;
        return 0;
    }

    uint8_t m[4];
    off_t moff = magic_byte_offset(fmt) + (off_t)offset;
    int rc = read_magic(path, via, moff, m, errmsg);
    if (rc)
        return rc;
    /* A System V R2 superblock from the 68k port aligns daddr_t/time_t to 2
     * bytes, not 4, which moves the magic from 504 to 496 (v7fs.c:
     * sysv_layout).  Where the magic is found names the packing.  R4 never
     * ran on that port, so only the R2 shape is tried. */
    if (fmt->dyn_bsize && fmt->magic == V7_SYSV_MAGIC && !fmt->has_state &&
        bo_get32le(m) != fmt->magic && bo_get32be(m) != fmt->magic &&
        bo_get32me(m) != fmt->magic) {
        int pack2 = fmt->magic_off == V7_SYSV_MAGIC_OFF2;   /* the other layout */
        uint8_t m2[4];
        off_t moff2 = moff + (pack2 ? 8 : -8);
        rc = read_magic(path, via, moff2, m2, errmsg);
        if (rc)
            return rc;
        if (bo_get32le(m2) == fmt->magic || bo_get32be(m2) == fmt->magic ||
            (pack2 == 0 && bo_get32me(m2) == fmt->magic)) {
            fmt->pack4 = pack2;
            fmt->magic_off = pack2 ? V7_SYSV_MAGIC_OFF : V7_SYSV_MAGIC_OFF2;
            memcpy(m, m2, sizeof m);
        }
    }

    /* A format whose superblock may be in another place: try those too. */
    for (int i = 0; i < 2 && fmt->magic_alt[i] && !magic_is(fmt, bo_get32le(m)) &&
                    !magic_is(fmt, bo_get32be(m)); i++) {
        uint8_t m3[4];
        if (read_magic(path, via, (off_t)fmt->magic_alt[i] + (off_t)offset, m3, errmsg) == 0 &&
            (magic_is(fmt, bo_get32le(m3)) || magic_is(fmt, bo_get32be(m3))))
            memcpy(m, m3, sizeof m);
    }
    int le = magic_is(fmt, bo_get32le(m));
    int be = magic_is(fmt, bo_get32be(m));
    int me = magic_is(fmt, bo_get32me(m));

    if (arch_bo) {
        if (magic_is(fmt, arch_bo->get32(m))) {
            fmt->bo = arch_bo;             /* the arch matches the magic */
            return 0;
        }
        if (le || be || me) {              /* valid magic, but the other order */
            const byte_order_ops_t *det = le ? &bo_le : be ? &bo_be : &bo_me;
            snprintf(msgbuf, FILSYS_TEXT_LEN,
                     "superblock magic is %s, but arch '%s' is %s",
                     bo_endian_name(det), arch, bo_endian_name(arch_bo));
            if (errmsg) *errmsg = msgbuf;
            return -EINVAL;
        }
        if (force) {                       /* wrong magic, but the user insists */
            fmt->bo = arch_bo;
            fmt->ignore_magic = 1;
            return 0;
        }
        snprintf(msgbuf, FILSYS_TEXT_LEN,
                 "bad superblock magic 0x%08x (expected 0x%08x); use -F to force arch '%s'",
                 bo_get32le(m), fmt->magic, arch);
        if (errmsg) *errmsg = msgbuf;
        return -EILSEQ;
    }

    if (le) { fmt->bo = &bo_le; return 0; }
    if (be) { fmt->bo = &bo_be; return 0; }
    if (me) { fmt->bo = &bo_me; return 0; }
    snprintf(msgbuf, FILSYS_TEXT_LEN,
             "bad superblock magic 0x%08x (expected 0x%08x); cannot determine byte order",
             bo_get32le(m), fmt->magic);
    if (errmsg) *errmsg = msgbuf;
    return -EILSEQ;
}

