/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* ffs.h - what the rest of the engine knows of the Fast File System. */
#ifndef FFS_H
#define FFS_H

#include "filsys_ops.h"

enum {
    FFS_UFS1_MAGIC = 0x011954,
    FFS_UFS2_MAGIC = 0x19540119,
    FFS_UFS2EA_MAGIC = 0x19012038,   /* NetBSD's UFS2 with extended attributes: the same layout */
    FFS_MAGIC_OFF  = 8192 + 1372,   /* byte offset of fs_magic in the volume */
    FFS_MAXNAMLEN  = 255,
    FFS_ROOTINO    = 2,
};

/* What CGSIZE counts beside the maps: FreeBSD's and OpenBSD's header (with the
 * one-cylinder tables, or without them) and NetBSD's. */
enum { CGHDR = 178, CGHDR2 = 172, CGHDR_NB = 186, CGHDR2_NB = 180 };

/* ffs_mkfs.c: how each system's newfs divides a volume into cylinder groups. */
enum {
    FFS_BY_OPENBSD,             /* 4.2 on */
    FFS_BY_FREEBSD,             /* 9.1 on: an inode for two fragments */
    FFS_BY_FREEBSD5,            /* 5.0 to 9.0: for four */
    FFS_BY_NETBSD,              /* 2.0 on */
    FFS_NRULES
};
typedef struct {
    uint32_t bsize, fsize, frag, iblkno, contig, dinode;
    int ufs2;
} ffs_shape;
typedef struct {
    uint32_t fpg, ipg, ncg, size;   /* size: less a last group left off */
} ffs_groups;
/* For a volume of `total` fragments; -1 if the shape is absurd or it does not fit. */
int ffs_group_layout(const ffs_shape *s, uint32_t total, int rule, ffs_groups *out);

/* ffsfs.c: whose volume it is (a filsys_flavor_t), the tells that say so as
 * text, and fsck's notes on them; the number of tells that disagree. */
int ffs_flavor_of(const filsys_edition_t *fs);
int ffs_marks_text(const filsys_edition_t *fs, char *buf, size_t n);
/* "netbsd" and so on to a filsys_flavor_t, or -1; a set of them as text,
 * "netbsd|freebsd", returning how many; and the choice of one for a volume. */
int ffs_system_by_name(const char *name);
const char *ffs_system_name(int flavor);
int ffs_systems_text(unsigned mask, char *buf, size_t n);
int ffs_choose_system(filsys_edition_t *fs, const char *name);
unsigned ffs_survey(filsys_edition_t *fs);
void ffs_examine(filsys_edition_t *fs);
const char *ffs_note_of(const filsys_edition_t *fs);
int ffs_check_marks(filsys_edition_t *fs);
uint32_t ffs_crc32c(uint32_t crc, const uint8_t *p, size_t n);
uint32_t ffs_ckhash_kept(const filsys_edition_t *fs);
/* FreeBSD's fs_metackhash bits, and the flag that says they are in force */
enum {
    CK_SUPERBLOCK = 1, CK_CYLGRP = 2, CK_INODE = 4, CK_OTHERS = 0x18,
    FLAGS_DOSOFTDEP = 0x02,     /* soft updates: FreeBSD 5 and later */
    FLAGS_METACKHASH = 0x200
};
/* 1 if the inode `di` is in use and its check hash is wrong: it is put right
 * in `di`, for the caller to write or not. */
int ffs_dinode_rehash(const filsys_edition_t *fs, uint8_t *di);
/* May the check repair this?  Asks as the mode says. */
int ffs_may_mend(const filsys_edition_t *fs, int mode, filsys_ask_t *ask,
                 const char *what, uint32_t n);
void ffs_verify_hashes(filsys_edition_t *fs, filsys_check_t *rep, int mode,
                       filsys_ask_t *ask);
void ffs_verify_cg_hashes(filsys_edition_t *fs, filsys_check_t *rep, int mode,
                          filsys_ask_t *ask);
int ffs_note_parent(filsys_edition_t *fs, uint32_t dir, uint32_t parent);

/* alloc_ffs.c */
uint32_t ffs_nfrags(const filsys_edition_t *fs, filsys_bno_t lbn, uint64_t size);
int ffs_grow_tail(filsys_edition_t *fs, filsys_inode_t *ip, uint64_t size);
int ffs_widen_tail(filsys_edition_t *fs, filsys_inode_t *ip);
int ffs_trim_tail(filsys_edition_t *fs, filsys_inode_t *ip, uint64_t held,
                  filsys_blklist_t *later);
int ffs_drop_tail(filsys_edition_t *fs, filsys_inode_t *ip, filsys_bno_t first,
                  filsys_blklist_t *later);
int ffs_free_run(filsys_edition_t *fs, filsys_bno_t bno, uint32_t n);
int ffs_count_dir(filsys_edition_t *fs, uint32_t ino, int d);

/* 4.2BSD's cylinder group, struct ocg: everything at a fixed place. */
enum {
    OCG_BTOT = 84,              /* free blocks in each of 32 cylinders */
    OCG_B = 212,                /* and at each of 8 rotational positions */
    OCG_IUSED = 724, OCG_MAGIC_OFF = 980, OCG_FREE = 984,
    OCG_MAXCPG = 32, OCG_NRPOS = 8, OCG_MAXIPG = 2048,
};

/* ffsfs.c */
int ffs_clear_inode(filsys_edition_t *fs, uint32_t ino);
int ffs_sectors(filsys_edition_t *fs, const filsys_inode_t *ip, uint64_t *out);
int ffs_mark_extra(filsys_edition_t *fs, const filsys_inode_t *ip, filsys_chkctx_t *cx);
void ffs_walk_free(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_check_t *rep);
filsys_bno_t ffs_makefree(filsys_edition_t *fs, filsys_chkctx_t *cx);
int ffs_cg_layout(const filsys_edition_t *fs, uint32_t cg, uint8_t *b,
                  uint32_t cpg, uint32_t nrpos);
uint32_t ffs_block_units(filsys_edition_t *fs, const filsys_inode_t *ip,
                         filsys_bno_t lbn);
void ffs_claim_meta(filsys_edition_t *fs, filsys_chkctx_t *cx);
int ffs_bind(filsys_edition_t *fs, const uint8_t *sb);
void ffs_forget(filsys_edition_t *fs);
int ffs_put_root(filsys_edition_t *fs, const filsys_inode_t *ip);
int ffs_mkfs(filsys_edition_t *fs, uint64_t sectors, uint32_t bsize,
             int flavor, const char **why);
const char *ffs_flavor_name(int flavor);   /* "4.4BSD", "OpenBSD", ..., or "" */
int ffs_flush(filsys_edition_t *fs);

extern const struct filsys_ops ffs_ops;
extern const alloc_ops_t ffs_alloc_ops;
extern const struct filsys_dir_ops dir_ffs;

uint32_t ffs_time_grain(const filsys_edition_t *fs);
/* The range of times an inode of this volume holds, and their grain in
 * nanoseconds. */
void ffs_time_limits(const filsys_edition_t *fs, int64_t *min, int64_t *max,
                     uint32_t *gran);

#endif /* FFS_H */
