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

extern const struct filsys_ops ffs_ops;
extern const alloc_ops_t ffs_alloc_ops;
extern const struct filsys_dir_ops dir_ffs;

#endif /* FFS_H */
