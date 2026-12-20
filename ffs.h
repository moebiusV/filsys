/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* ffs.h - what the rest of the engine knows of the Fast File System. */
#ifndef FFS_H
#define FFS_H

#include "filsys_ops.h"

enum {
    FFS_UFS1_MAGIC = 0x011954,
    FFS_MAGIC_OFF  = 8192 + 1372,   /* byte offset of fs_magic in the volume */
    FFS_MAXNAMLEN  = 255,
    FFS_ROOTINO    = 2,
};

/* alloc_ffs.c */
uint32_t ffs_nfrags(const filsys_edition_t *fs, filsys_bno_t lbn, uint64_t size);
int ffs_widen_tail(filsys_edition_t *fs, filsys_inode_t *ip);
int ffs_trim_tail(filsys_edition_t *fs, filsys_inode_t *ip, uint64_t held);
int ffs_drop_tail(filsys_edition_t *fs, filsys_inode_t *ip, filsys_bno_t first);
int ffs_count_dir(filsys_edition_t *fs, uint32_t ino, int d);

/* ffs.c */
int ffs_clear_inode(filsys_edition_t *fs, uint32_t ino);
int ffs_flush(filsys_edition_t *fs);

extern const struct filsys_ops ffs_ops;
extern const alloc_ops_t ffs_alloc_ops;
extern const struct filsys_dir_ops dir_ffs;

#endif /* FFS_H */
